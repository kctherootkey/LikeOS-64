/* Host harness of the SoftMAC drivers: a client connection end to end over
 * a simulated access point (see conn_sim.h).
 *
 * The checks of a connection, as the original SoftMAC stack makes the
 * driver calls (net80211 follows it):
 *   - the interface open gives every AC sane EDCA parameters (conf_tx
 *     after add_interface); every conf_tx has a CWmin/CWmax of 2^n - 1,
 *     CWmin <= CWmax and an AIFSN of 1..15;
 *   - the link gets its channel (add_chanctx, or config() with the AP's
 *     channel for drivers on the emulated contexts) with the EDCA
 *     parameters, BSSID, basic rates and beacon interval already in the
 *     link configuration, then the driver hears of them
 *     (BSSID|BASIC_RATES|BEACON_INT), then the AP station is added
 *     (NOTEXIST -> NONE) with its rates, mgd_prepare_tx, the
 *     authentication frame on the AP's channel, NONE -> AUTH;
 *   - at the association the AP's EDCA parameters (conf_tx), AUTH ->
 *     ASSOC (or sta_add) with the station's rates, HT/VHT/HE capabilities
 *     and the AID in place, then ASSOC on the interface with the DTIM
 *     period, AID, QoS, BSSID, beacon interval and basic rates set, the
 *     QOS change at or after it;
 *   - the keys after the association, the station authorized after them;
 *   - the disconnection: mgd_prepare_tx (deauthentication), the
 *     pairwise key removed before the station leaves ASSOC, the station
 *     gone, then ASSOC cleared, the default EDCA parameters, the channel
 *     released; no key added afterwards.
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "connsim"
#include "kernel/ke/hrtimer.h"
#include "kernel/net/net80211/ieee80211_i.h"
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/nl80211_int.h"
#include "hnet.h"
#include "conn_sim.h"

int cs_air_frames;
int cs_trace;

/* the harness's environment (host/wifi/iwl_host.c, when linked) */
const char *iwlh_getenv(const char *name) __attribute__((weak));

/* ===========================================================================
 * The nl80211 client (the requests wpa_supplicant makes)
 * ======================================================================== */

struct nlb {
	u8 buf[4096];
	u32 len;
	struct nlmsghdr *cur;
};

static u32 g_seq = 1;
static u16 g_nl80211_id;
static u32 g_grp_scan, g_grp_mlme;
static u32 g_port, g_events, g_owner;
static u8 g_rx[65536 + 64];

static void nlb_start(struct nlb *b, u16 type, u16 flags, u8 cmd)
{
	struct genlmsghdr *g;

	memset(b->buf, 0, NLMSG_HDRLEN + GENL_HDRLEN);
	b->cur = (struct nlmsghdr *)b->buf;
	b->cur->nlmsg_type = type;
	b->cur->nlmsg_flags = NLM_F_REQUEST | flags;
	b->cur->nlmsg_seq = g_seq++;
	g = (struct genlmsghdr *)(b->buf + NLMSG_HDRLEN);
	g->cmd = cmd;
	g->version = 1;
	b->len = NLMSG_HDRLEN + GENL_HDRLEN;
	b->cur->nlmsg_len = b->len;
}

static struct nlattr *nlb_put(struct nlb *b, u16 type, const void *data, int len)
{
	struct nlattr *a = (struct nlattr *)(b->buf + b->len);
	int total = NLA_ALIGN(NLA_HDRLEN + len);

	T_ASSERT(b->len + (u32)total <= sizeof(b->buf));
	memset(a, 0, (size_t)total);
	a->nla_type = type;
	a->nla_len = (u16)(NLA_HDRLEN + len);
	if (len)
		memcpy((u8 *)a + NLA_HDRLEN, data, (size_t)len);
	b->len += (u32)total;
	b->cur->nlmsg_len = b->len;
	return a;
}

static void nlb_u32(struct nlb *b, u16 type, u32 v)
{
	nlb_put(b, type, &v, 4);
}

static void nlb_u16(struct nlb *b, u16 type, u16 v)
{
	nlb_put(b, type, &v, 2);
}

static void nlb_u8(struct nlb *b, u16 type, u8 v)
{
	nlb_put(b, type, &v, 1);
}

static void nlb_flag(struct nlb *b, u16 type)
{
	nlb_put(b, type, NULL, 0);
}

static struct nlattr *nlb_nest(struct nlb *b, u16 type)
{
	return nlb_put(b, type | NLA_F_NESTED, NULL, 0);
}

static void nlb_nest_end(struct nlb *b, struct nlattr *n)
{
	n->nla_len = (u16)(b->buf + b->len - (u8 *)n);
}

static const struct nlattr *gattr(const struct nlmsghdr *nlh, int type)
{
	return nlmsg_find_attr(nlh, GENL_HDRLEN, type);
}

static u8 gcmd(const struct nlmsghdr *nlh)
{
	return ((const struct genlmsghdr *)nlmsg_data(nlh))->cmd;
}

static int nl_req(u32 port, struct nlb *b,
		  void (*fn)(const struct nlmsghdr *nlh, void *ctx), void *ctx)
{
	u32 seq = b->cur->nlmsg_seq;
	int ret = 1;

	b->cur->nlmsg_flags |= NLM_F_ACK;
	T_EQ(hn_send(port, b->buf, b->len), 0);
	while (ret == 1) {
		int n = hn_recv(port, g_rx, sizeof(g_rx));
		int rem;
		const struct nlmsghdr *nlh;

		if (n == -EAGAIN)
			break;
		T_ASSERT(n > 0 && n <= (int)sizeof(g_rx));
		rem = n;
		for (nlh = (const void *)g_rx; nlmsg_ok(nlh, rem);
		     nlh = nlmsg_next(nlh, &rem)) {
			if (nlh->nlmsg_seq != seq)
				continue;
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				const struct nlmsgerr *e = nlmsg_data(nlh);

				ret = e->error;
				break;
			}
			if (nlh->nlmsg_type == NLMSG_DONE) {
				ret = *(const int *)nlmsg_data(nlh);
				break;
			}
			if (fn)
				fn(nlh, ctx);
		}
	}
	return ret == 1 ? -ETIME : ret;
}

static void resolve_cb(const struct nlmsghdr *nlh, void *ctx)
{
	const struct nlattr *id = gattr(nlh, CTRL_ATTR_FAMILY_ID);
	const struct nlattr *grps = gattr(nlh, CTRL_ATTR_MCAST_GROUPS);
	const struct nlattr *g;
	int rem;

	(void)ctx;
	if (id)
		g_nl80211_id = nla_get_u16(id);
	if (!grps)
		return;
	nla_for_each_nested(g, grps, rem) {
		const struct nlattr *name = nla_find_nested(g, CTRL_ATTR_MCAST_GRP_NAME);
		const struct nlattr *gid = nla_find_nested(g, CTRL_ATTR_MCAST_GRP_ID);

		if (!name || !gid)
			continue;
		if (!strcmp(nla_data(name), "scan"))
			g_grp_scan = nla_get_u32(gid);
		else if (!strcmp(nla_data(name), "mlme"))
			g_grp_mlme = nla_get_u32(gid);
	}
}

/* ===========================================================================
 * The access points
 * ======================================================================== */

struct cs_ap cs_ap24 = {
	.ssid = "likeos-ht", .addr = { 0x02, 0x00, 0x00, 0x00, 0x24, 0x01 },
	.freq = 2412, .chan = 1,
};
struct cs_ap cs_ap5 = {
	.ssid = "likeos-he", .addr = { 0x02, 0x00, 0x00, 0x00, 0x50, 0x01 },
	.freq = 5180, .chan = 36, .five_ghz = 1,
};

static struct cs_dev *g_d;
static struct ieee80211_local *g_local;
static struct cs_ap *g_ap; /* the one the client connects to */
static u16 g_ap_seq;
static u64 g_last_beacon_tick; /* (timer wheel ticks) */
static bool g_hw_scan_pending;
static bool g_sae; /* the access points run WPA3-Personal (SAE, MFP required) */

static u8 *put_ie(u8 *p, u8 id, const void *data, u8 len)
{
	*p++ = id;
	*p++ = len;
	memcpy(p, data, len);
	return p + len;
}

/* the BSS's elements (beacon, probe and association responses) */
static int ap_ies(const struct cs_ap *ap, u8 *p0, bool assoc_resp)
{
	static const u8 rates24[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
				      0x18, 0x24 };
	static const u8 xrates24[] = { 0x30, 0x48, 0x60, 0x6c };
	static const u8 rates5[] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48,
				     0x60, 0x6c };
	static const u8 rsn[] = { 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				  0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f,
				  0xac, 0x02, 0x00, 0x00 };
	/* WMM parameters: BE aifsn 3 cw 15/1023, BK 7, VI 2 7/15, VO 2 3/7 */
	static const u8 wmm[] = { 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01, 0x80, 0x00,
				  0x03, 0xa4, 0x00, 0x00, 0x27, 0xa4, 0x00, 0x00,
				  0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00 };
	struct ieee80211_ht_cap htc = {};
	struct ieee80211_ht_operation hto = {};
	u8 *p = p0;
	u8 ch = ap->chan;

	if (!assoc_resp)
		p = put_ie(p, WLAN_EID_SSID, ap->ssid, (u8)strlen(ap->ssid));
	if (ap->five_ghz) {
		p = put_ie(p, WLAN_EID_SUPP_RATES, rates5, sizeof(rates5));
		if (!assoc_resp)
			p = put_ie(p, WLAN_EID_DS_PARAMS, &ch, 1);
	} else {
		p = put_ie(p, WLAN_EID_SUPP_RATES, rates24, sizeof(rates24));
		if (!assoc_resp) {
			u8 erp = 0; /* no protection, short preamble */

			p = put_ie(p, WLAN_EID_DS_PARAMS, &ch, 1);
			p = put_ie(p, WLAN_EID_ERP_INFO, &erp, 1);
		}
		p = put_ie(p, WLAN_EID_EXT_SUPP_RATES, xrates24,
			   sizeof(xrates24));
	}
	/* WPA3-Personal: AKM SAE, MFP capable and required */
	static const u8 rsn_sae[] = { 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				      0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f,
				      0xac, 0x08, 0xc0, 0x00 };

	if (!assoc_resp)
		p = g_sae ? put_ie(p, WLAN_EID_RSN, rsn_sae, sizeof(rsn_sae)) :
			    put_ie(p, WLAN_EID_RSN, rsn, sizeof(rsn));
	htc.cap_info = cpu_to_le16(IEEE80211_HT_CAP_SGI_20 |
				   (ap->five_ghz ? IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
							   IEEE80211_HT_CAP_SGI_40 : 0));
	htc.ampdu_params_info = IEEE80211_HT_MAX_AMPDU_64K;
	htc.mcs.rx_mask[0] = 0xff;
	htc.mcs.rx_mask[1] = 0xff;
	htc.mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
	p = put_ie(p, WLAN_EID_HT_CAPABILITY, &htc, sizeof(htc));
	hto.primary_chan = ap->chan;
	if (ap->five_ghz)
		hto.ht_param = IEEE80211_HT_PARAM_CHA_SEC_ABOVE |
			       IEEE80211_HT_PARAM_CHAN_WIDTH_ANY;
	p = put_ie(p, WLAN_EID_HT_OPERATION, &hto, sizeof(hto));
	if (ap->five_ghz) {
		struct ieee80211_vht_cap vc = {};
		struct ieee80211_vht_operation vo = {};
		u8 he[64], *h = he;

		vc.vht_cap_info = cpu_to_le32(IEEE80211_VHT_CAP_SHORT_GI_80 |
					      IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454);
		vc.supp_mcs.rx_mcs_map = cpu_to_le16(0xfffa);
		vc.supp_mcs.tx_mcs_map = cpu_to_le16(0xfffa);
		p = put_ie(p, WLAN_EID_VHT_CAPABILITY, &vc, sizeof(vc));
		vo.chan_width = IEEE80211_VHT_CHANWIDTH_80MHZ;
		vo.center_freq_seg0_idx = 42;
		vo.basic_mcs_set = cpu_to_le16(0xfffc);
		p = put_ie(p, WLAN_EID_VHT_OPERATION, &vo, sizeof(vo));
		/* HE capabilities: 40/80 MHz in 5 GHz, MCS 0-11 for two
		 * streams in 80 MHz */
		memset(he, 0, sizeof(he));
		*h++ = WLAN_EID_EXT_HE_CAPABILITY;
		h[0] = IEEE80211_HE_MAC_CAP0_HTC_HE; /* MAC capabilities (6) */
		h += 6;
		h[0] = IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G;
		h += 11; /* PHY capabilities */
		put_unaligned_le16(0xfffa, h); /* rx MCS 80 */
		put_unaligned_le16(0xfffa, h + 2); /* tx MCS 80 */
		h += 4;
		p = put_ie(p, WLAN_EID_EXTENSION, he, (u8)(h - he));
		/* HE operation: BSS colour 5, default PE duration 4, TXOP
		 * RTS threshold 1023 (none), basic MCS 0-7 for one stream */
		h = he;
		*h++ = WLAN_EID_EXT_HE_OPERATION;
		put_unaligned_le32(u32_encode_bits(4, IEEE80211_HE_OPERATION_DFLT_PE_DURATION_MASK) |
				   u32_encode_bits(1023, IEEE80211_HE_OPERATION_RTS_THRESHOLD_MASK) |
				   u32_encode_bits(5, IEEE80211_HE_OPERATION_BSS_COLOR_MASK),
				   h);
		h += 4;
		put_unaligned_le16(0xfffc, h);
		h += 2;
		p = put_ie(p, WLAN_EID_EXTENSION, he, (u8)(h - he));
		/* MU EDCA parameter set */
		h = he;
		*h++ = WLAN_EID_EXT_HE_MU_EDCA;
		*h++ = 0x01; /* QoS info: count 1 */
		for (int ac = 0; ac < 4; ac++) {
			*h++ = (u8)((ac << 5) | 8); /* ACI, AIFSN 8 */
			*h++ = 0x99; /* ECWmin/max 9/9 */
			*h++ = 0xff; /* timer */
		}
		p = put_ie(p, WLAN_EID_EXTENSION, he, (u8)(h - he));
	}
	p = put_ie(p, WLAN_EID_VENDOR_SPECIFIC, wmm, sizeof(wmm));
	return (int)(p - p0);
}

/* The radio's current channel (0: unknown). */
static u16 radio_freq(void)
{
	struct ieee80211_local *local = g_local;
	struct ieee80211_chanctx_conf *conf;
	struct ieee80211_sub_if_data *sdata;
	u16 f = 0;

	if (local->emulate_chanctx)
		return local->hw.conf.chandef.chan ?
			       local->hw.conf.chandef.chan->center_freq : 0;
	if (local->scan_chandef.chan && test_bit(SCAN_SW_SCANNING, &local->scanning))
		return local->scan_chandef.chan->center_freq;
	rcu_read_lock();
	list_for_each_entry_rcu(sdata, &local->interfaces, list) {
		conf = rcu_dereference(sdata->vif.bss_conf.chanctx_conf);
		if (conf && conf->def.chan) {
			f = conf->def.chan->center_freq;
			break;
		}
	}
	rcu_read_unlock();
	return f;
}

static void air_rx(const u8 *frame, int len, u16 freq, u32 flags)
{
	struct ieee80211_rx_status st = {};
	sk_buff_t *skb;

	st.freq = freq;
	st.band = freq > 5000 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st.signal = -40;
	st.encoding = RX_ENC_LEGACY;
	st.rate_idx = 0;
	st.flag = flags;
	st.chains = 1;
	st.chain_signal[0] = -40;
	if (g_d->rx && g_d->rx(g_d->ctx, frame, len, &st))
		return;
	skb = dev_alloc_skb((unsigned int)len + 64);
	T_ASSERT(skb);
	skb_put_data(skb, frame, (unsigned int)len);
	/* hardware that hands the FCS up */
	if (ieee80211_hw_check(g_d->hw, RX_INCLUDES_FCS))
		put_unaligned_le32(~crc32_le(~0U, frame, (size_t)len),
				   skb_put(skb, 4));
	memcpy(IEEE80211_SKB_RXCB(skb), &st, sizeof(st));
	local_bh_disable();
	ieee80211_rx_napi(g_d->hw, NULL, skb, NULL);
	local_bh_enable();
}

static void ap_send_mgmt(struct cs_ap *ap, u16 stype, const u8 *da,
			 const u8 *body, int blen)
{
	u8 f[1024];
	struct ieee80211_hdr_3addr *h = (void *)f;

	memset(f, 0, 24);
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | stype);
	memcpy(h->addr1, da, ETH_ALEN);
	memcpy(h->addr2, ap->addr, ETH_ALEN);
	memcpy(h->addr3, ap->addr, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16((u16)(g_ap_seq++ << 4));
	memcpy(f + 24, body, (size_t)blen);
	air_rx(f, 24 + blen, ap->freq, 0);
}

static void ap_beacon(struct cs_ap *ap, bool probe_resp, const u8 *da)
{
	u8 body[768];
	int n = 12;

	memset(body, 0, 12);
	/* the TSF (us) on the beacons' clock */
	put_unaligned_le64(timer_ticks() * 10000ULL, body);
	put_unaligned_le16(100, body + 8); /* beacon interval */
	put_unaligned_le16(WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_PRIVACY |
				   WLAN_CAPABILITY_SHORT_SLOT_TIME |
				   WLAN_CAPABILITY_SHORT_PREAMBLE,
			   body + 10);
	n += ap_ies(ap, body + 12, false);
	if (!probe_resp) {
		u8 tim[4] = { 0, 2, 0, 0 }; /* DTIM count 0, period 2 */

		n = (int)(put_ie(body + n, WLAN_EID_TIM, tim, sizeof(tim)) - body);
	}
	/* (a scan that heard the AP: a probe response or a beacon) */
	ap->probes++;
	ap_send_mgmt(ap, probe_resp ? IEEE80211_STYPE_PROBE_RESP :
				      IEEE80211_STYPE_BEACON,
		     probe_resp ? da : (const u8 *)"\xff\xff\xff\xff\xff\xff",
		     body, n);
}

/* A data frame from the AP to the client: an EAPOL frame (unprotected)
 * or an IPv4 frame (protected, decrypted by the "hardware"). */
/* ---- the AP's CCMP: real encryption for keys the station keeps in
 * software ----
 *
 * A key the driver declined (or one it uses only for data, with the
 * management frames in software) leaves the crypto to the stack: the
 * AP then sends real CCMP (correct PN, MIC) and decrypts and verifies
 * (MIC, PN) what the station encrypted itself.  Frames with a key in
 * the hardware keep the model's path (the AP's data handed up as the
 * hardware decrypts it). */
static struct ieee80211_vif *g_vif; /* (defined below) */

static struct ap_key {
	bool set;
	struct crypto_ccm_ctx ccm;
	u64 tx_pn; /* the last PN the AP sent with the key */
	u64 rx_pn; /* the last PN the AP accepted from the station */
} g_ap_keys[2][4]; /* [pairwise][key index] */
static int g_ap_crypt_errors, g_ap_sw_rx, g_ap_sw_tx;

static void ap_keys_clear(void)
{
	for (int p = 0; p < 2; p++)
		for (int i = 0; i < 4; i++)
			crypto_ccm_clear(&g_ap_keys[p][i].ccm);
	memset(g_ap_keys, 0, sizeof(g_ap_keys));
}

static void ap_key_set(bool pairwise, u8 idx, const u8 *key, u32 cipher)
{
	struct ap_key *k;

	if (cipher != WLAN_CIPHER_SUITE_CCMP || idx >= 4)
		return;
	k = &g_ap_keys[pairwise][idx];
	memset(k, 0, sizeof(*k));
	T_EQ(crypto_ccm_setkey(&k->ccm, key, 16, CRYPTO_CCMP_MIC_LEN), 0);
	k->set = true;
}

/* Whether the station holds its key for the AP's frames in the
 * hardware (pairwise: the AP station's key; else the group key). */
static bool sta_key_in_hw(const struct cs_ap *ap, bool pairwise, u8 idx)
{
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_key *key = NULL;
	struct sta_info *sta;
	bool hw;

	if (!g_vif)
		return true;
	sdata = vif_to_sdata(g_vif);
	rcu_read_lock();
	sta = sta_info_get(sdata, ap->addr);
	if (sta && pairwise)
		key = rcu_dereference(sta->ptk[idx]);
	else if (sta)
		key = rcu_dereference(sta->gtk[idx]);
	hw = key && (key->flags & KEY_FLAG_UPLOADED_TO_HARDWARE);
	rcu_read_unlock();
	return hw;
}

/* Encrypt the frame of hdr_len header bytes and `len' payload bytes
 * at f (room for the CCMP header and the MIC behind it): returns the
 * new length, 0 without the key. */
static int ap_ccmp_encrypt(u8 *f, int hdr_len, int len, bool pairwise, u8 idx)
{
	struct ap_key *k = &g_ap_keys[pairwise][idx];
	u8 aad[CRYPTO80211_AAD_MAX], nonce[CRYPTO_CCMP_NONCE_LEN];
	u8 *iv = f + hdr_len;
	size_t aad_len;
	u64 pn;

	if (!k->set)
		return 0;
	memmove(iv + IEEE80211_CCMP_HDR_LEN, iv, (size_t)len);
	pn = ++k->tx_pn;
	iv[0] = (u8)pn;
	iv[1] = (u8)(pn >> 8);
	iv[2] = 0;
	iv[3] = (u8)(0x20 | idx << 6);
	iv[4] = (u8)(pn >> 16);
	iv[5] = (u8)(pn >> 24);
	iv[6] = (u8)(pn >> 32);
	iv[7] = (u8)(pn >> 40);
	aad_len = crypto80211_ccmp_aad(f, (size_t)hdr_len, 0, aad);
	T_ASSERT(aad_len);
	T_EQ(crypto80211_ccmp_nonce(f, (size_t)hdr_len, pn, nonce), 0);
	T_EQ(crypto_ccm_encrypt(&k->ccm, nonce, CRYPTO_CCMP_NONCE_LEN, aad,
				aad_len, iv + IEEE80211_CCMP_HDR_LEN, (size_t)len,
				iv + IEEE80211_CCMP_HDR_LEN + len), 0);
	g_ap_sw_tx++;
	return hdr_len + IEEE80211_CCMP_HDR_LEN + len + CRYPTO_CCMP_MIC_LEN;
}

/* A protected frame the station encrypted in software: decrypted and
 * verified (key, MIC, PN larger than the last one accepted) into out;
 * the plaintext payload's length, or -1. */
static int ap_ccmp_decrypt(const u8 *d, int len, u8 *out, int outlen)
{
	const struct ieee80211_hdr *h = (const void *)d;
	int hl = ieee80211_hdrlen(h->frame_control);
	u8 aad[CRYPTO80211_AAD_MAX], nonce[CRYPTO_CCMP_NONCE_LEN];
	const u8 *iv = d + hl;
	bool pairwise = !is_multicast_ether_addr(h->addr1);
	struct ap_key *k;
	size_t aad_len;
	int n, idx;
	u64 pn;

	n = len - hl - IEEE80211_CCMP_HDR_LEN - CRYPTO_CCMP_MIC_LEN;
	if (n < 0 || n > outlen || !(iv[3] & 0x20)) {
		kprintf("  AP: a software-protected frame of %d bytes without a CCMP header\n",
			len);
		goto bad;
	}
	idx = iv[3] >> 6;
	k = &g_ap_keys[pairwise][idx];
	if (!k->set) {
		kprintf("  AP: a software-protected frame with no %s key %d\n",
			pairwise ? "pairwise" : "group", idx);
		goto bad;
	}
	pn = (u64)iv[0] | (u64)iv[1] << 8 | (u64)iv[4] << 16 |
	     (u64)iv[5] << 24 | (u64)iv[6] << 32 | (u64)iv[7] << 40;
	if (pn <= k->rx_pn) {
		kprintf("  AP: PN %llu not above %llu (replay)\n",
			(unsigned long long)pn, (unsigned long long)k->rx_pn);
		goto bad;
	}
	aad_len = crypto80211_ccmp_aad(d, (size_t)hl, 0, aad);
	if (!aad_len || crypto80211_ccmp_nonce(d, (size_t)hl, pn, nonce))
		goto bad;
	memcpy(out, iv + IEEE80211_CCMP_HDR_LEN, (size_t)n);
	if (crypto_ccm_decrypt(&k->ccm, nonce, CRYPTO_CCMP_NONCE_LEN, aad,
			       aad_len, out, (size_t)n,
			       iv + IEEE80211_CCMP_HDR_LEN + n)) {
		kprintf("  AP: MIC failure (frame control 0x%04x, PN %llu)\n",
			le16_to_cpu(h->frame_control), (unsigned long long)pn);
		goto bad;
	}
	k->rx_pn = pn;
	g_ap_sw_rx++;
	return n;
bad:
	g_ap_crypt_errors++;
	return -1;
}

static void ap_send_data(struct cs_ap *ap, bool eapol)
{
	static const u8 snap_ip[] = { 0xaa, 0xaa, 0x03, 0, 0, 0, 0x08, 0x00 };
	static const u8 snap_pae[] = { 0xaa, 0xaa, 0x03, 0, 0, 0, 0x88, 0x8e };
	static const u8 host[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x77, 0x01 };
	u8 f[256];
	struct ieee80211_hdr_3addr *h = (void *)f;
	u16 fc = IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA |
		 IEEE80211_FCTL_FROMDS;
	int n = 24;

	memset(f, 0, sizeof(f));
	if (!eapol)
		fc |= IEEE80211_FCTL_PROTECTED;
	h->frame_control = cpu_to_le16(fc);
	memcpy(h->addr1, g_d->ndev->dev_addr, ETH_ALEN);
	memcpy(h->addr2, ap->addr, ETH_ALEN);
	memcpy(h->addr3, eapol ? ap->addr : host, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16((u16)(g_ap_seq++ << 4));
	memcpy(f + n, eapol ? snap_pae : snap_ip, 8);
	n += 8;
	if (eapol) {
		/* EAPOL-Key, message 1 of the 4-way handshake (the content
		 * is the supplicant's business) */
		f[n++] = 2;
		f[n++] = 3;
		put_unaligned_be16(95, f + n);
		n += 2;
		f[n++] = 2;
		put_unaligned_be16(0x008a, f + n);
		n += 2;
		put_unaligned_be16(16, f + n);
		n += 2;
		n += 95 - 5;
	} else {
		/* IPv4 header + UDP, 64 bytes */
		f[n] = 0x45;
		put_unaligned_be16(64, f + n + 2);
		f[n + 8] = 64;
		f[n + 9] = 17;
		n += 64;
	}
	if (!eapol && !sta_key_in_hw(ap, true, 0)) {
		/* the station decrypts in software: real CCMP on the air */
		n = ap_ccmp_encrypt(f, 24, n - 24, true, 0);
		T_ASSERT(n > 0);
		air_rx(f, n, ap->freq, 0);
		return;
	}
	air_rx(f, n, ap->freq, eapol ? 0 :
	       RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED | RX_FLAG_MIC_STRIPPED |
	       RX_FLAG_PN_VALIDATED);
}

/* ---- the frames the device sent ---- */

struct air_frame {
	struct air_frame *next;
	u32 flags; /* the tx info flags */
	bool hw_key;
	u8 iv_len; /* the IV the stack put in for the hardware's key */
	u16 freq; /* the radio's channel when it sent the frame */
	int len;
	u8 data[];
};

static DEFINE_SPINLOCK(g_air_lock);
static struct air_frame *g_air_head, **g_air_tail = &g_air_head;

static void air_capture(struct sk_buff *skb)
{
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
	struct air_frame *f;
	int len = (int)skb->len;

	if (len <= 0)
		return;
	f = kmalloc(sizeof(*f) + (size_t)len, GFP_ATOMIC);
	if (!f)
		return;
	f->next = NULL;
	f->flags = info->flags;
	f->hw_key = info->control.hw_key != NULL;
	f->iv_len = 0;
	if (info->control.hw_key && len >= 24) {
		u32 kf = info->control.hw_key->flags;
		bool mgmt = ieee80211_is_mgmt(((struct ieee80211_hdr *)skb->data)->frame_control);

		if ((kf & (IEEE80211_KEY_FLAG_GENERATE_IV |
			   IEEE80211_KEY_FLAG_PUT_IV_SPACE)) ||
		    (mgmt && (kf & IEEE80211_KEY_FLAG_GENERATE_IV_MGMT)))
			f->iv_len = info->control.hw_key->iv_len;
	}
	f->freq = g_local ? radio_freq() : 0;
	f->len = len;
	skb_copy_bits(skb, 0, f->data, len);
	spin_lock_bh(&g_air_lock);
	*g_air_tail = f;
	g_air_tail = &f->next;
	cs_air_frames++;
	spin_unlock_bh(&g_air_lock);
}

/* ---- block ack agreements (the station the originator) ---- */
static enum cs_addba g_addba_mode;
static struct cs_ba g_ba[IEEE80211_NUM_TIDS];
static int g_addba_req_total, g_delba_total, g_ba_err;

void cs_set_addba(enum cs_addba mode)
{
	g_addba_mode = mode;
}

const struct cs_ba *cs_ba(int tid)
{
	return &g_ba[tid & 15];
}

int cs_addba_requests(void)
{
	return g_addba_req_total;
}

int cs_delba_rx(void)
{
	return g_delba_total;
}

int cs_ba_errors(void)
{
	return g_ba_err;
}

static void ba_err(const char *what, int tid)
{
	kprintf("  AP: block ack: %s (TID %d)\n", what, tid);
	g_ba_err++;
}

/* A robust management frame of the AP (protected once the connection
 * uses management frame protection): as the hardware hands it up
 * decrypted, or real CCMP for a key the station keeps in software. */
static void ap_send_robust_mgmt(struct cs_ap *ap, u16 stype, const u8 *da,
				const u8 *body, int blen)
{
	u8 f[256 + IEEE80211_CCMP_HDR_LEN + CRYPTO_CCMP_MIC_LEN];
	struct ieee80211_hdr_3addr *h = (void *)f;
	int n;

	if (!g_sae || blen > 256) {
		ap_send_mgmt(ap, stype, da, body, blen);
		return;
	}
	memset(f, 0, 24);
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | stype |
				       IEEE80211_FCTL_PROTECTED);
	memcpy(h->addr1, da, ETH_ALEN);
	memcpy(h->addr2, ap->addr, ETH_ALEN);
	memcpy(h->addr3, ap->addr, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16((u16)(g_ap_seq++ << 4));
	memcpy(f + 24, body, (size_t)blen);
	if (sta_key_in_hw(ap, true, 0)) {
		air_rx(f, 24 + blen, ap->freq,
		       RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED |
		       RX_FLAG_MIC_STRIPPED | RX_FLAG_PN_VALIDATED);
		return;
	}
	n = ap_ccmp_encrypt(f, 24, blen, true, 0);
	T_ASSERT(n > 0);
	air_rx(f, n, ap->freq, 0);
}

/* A Block Ack action frame of the station (body: category onwards). */
static void ap_handle_back(struct cs_ap *ap, const u8 *sa, const u8 *b, int n)
{
	if (n < 2)
		return;
	if (b[1] == WLAN_ACTION_ADDBA_REQ) {
		u16 capab, tid, buf, ssn;
		u8 resp[9];

		if (n < 9) {
			ba_err("short ADDBA request", -1);
			return;
		}
		capab = get_unaligned_le16(b + 3);
		tid = (capab & IEEE80211_ADDBA_PARAM_TID_MASK) >> 2;
		buf = (capab & IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK) >> 6;
		ssn = get_unaligned_le16(b + 7) >> 4;
		g_addba_req_total++;
		if (!(capab & IEEE80211_ADDBA_PARAM_POLICY_MASK))
			ba_err("ADDBA request for a delayed block ack", tid);
		if (g_addba_mode == CS_ADDBA_SILENT)
			return;
		if (!buf || buf > 64)
			buf = 64;
		resp[0] = WLAN_CATEGORY_BACK;
		resp[1] = WLAN_ACTION_ADDBA_RESP;
		resp[2] = b[2]; /* the dialog token */
		put_unaligned_le16(g_addba_mode == CS_ADDBA_ACCEPT ?
				   WLAN_STATUS_SUCCESS :
				   WLAN_STATUS_REQUEST_DECLINED, resp + 3);
		put_unaligned_le16((u16)((capab & ~IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK) |
					 buf << 6), resp + 5);
		put_unaligned_le16(get_unaligned_le16(b + 5), resp + 7);
		if (g_addba_mode == CS_ADDBA_ACCEPT) {
			memset(&g_ba[tid], 0, sizeof(g_ba[tid]));
			g_ba[tid].active = 1;
			g_ba[tid].ssn = ssn;
			g_ba[tid].buf = buf;
			g_ba[tid].win_start = ssn;
		}
		ap_send_robust_mgmt(ap, IEEE80211_STYPE_ACTION, sa, resp,
				    sizeof(resp));
	} else if (b[1] == WLAN_ACTION_DELBA) {
		u16 params, tid;

		if (n < 6) {
			ba_err("short DELBA", -1);
			return;
		}
		params = get_unaligned_le16(b + 2);
		tid = (params & IEEE80211_DELBA_PARAM_TID_MASK) >> 12;
		g_delba_total++;
		/* the originator ends its own agreement */
		if (params & IEEE80211_DELBA_PARAM_INITIATOR_MASK)
			g_ba[tid].active = 0;
	}
}

/* An A-MPDU subframe of the station: within an agreement, not before
 * the AP's window (which moves forward with the subframes). */
static void ap_ba_data(const struct ieee80211_hdr *h)
{
	int tid = *ieee80211_get_qos_ctl((struct ieee80211_hdr *)h) & 15;
	struct cs_ba *ba = &g_ba[tid];
	u16 sn = le16_to_cpu(h->seq_ctrl) >> 4;
	u16 d;

	if (!ba->active) {
		ba_err("A-MPDU subframe without an agreement", tid);
		return;
	}
	d = (u16)((sn - ba->win_start) & IEEE80211_SN_MASK);
	if (d >= IEEE80211_SN_MODULO / 2) {
		ba_err("A-MPDU subframe before the window", tid);
		return;
	}
	if (d >= ba->buf)
		ba->win_start = (u16)((sn - ba->buf + 1) & IEEE80211_SN_MASK);
	ba->ampdu_rx++;
}

static void ap_handle(struct air_frame *af)
{
	const u8 *d = af->data;
	struct ieee80211_hdr *h = (void *)d;
	struct cs_ap *ap = g_ap;
	u16 fc, stype;

	if (af->flags & IEEE80211_TX_CTL_HW_80211_ENCAP) {
		/* an Ethernet frame for the device to encapsulate */
		if (!ap || af->len < 14 || !ether_addr_equal(d, ap->addr))
			return;
		ap->data_rx++;
		if (af->hw_key)
			ap->data_rx_protected++;
		if (get_unaligned_be16(d + 12) == ETH_P_PAE)
			ap->eapol_rx++;
		return;
	}
	if (af->len < 24)
		return;
	fc = le16_to_cpu(h->frame_control);
	stype = fc & IEEE80211_FCTL_STYPE;
	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT &&
	    stype == IEEE80211_STYPE_PROBE_REQ) {
		/* (the channel it went out on: the answer comes within
		 * microseconds, before the radio can leave) */
		u16 f = af->freq;
		struct cs_ap *aps[2] = { &cs_ap24, &cs_ap5 };

		if (cs_trace)
			kprintf("  [cs] probe request on the air (radio on %u MHz)\n", f);

		for (int i = 0; i < 2; i++)
			if (!f || f == aps[i]->freq)
				ap_beacon(aps[i], true, h->addr2);
		return;
	}
	if (!ap || !ether_addr_equal(h->addr1, ap->addr))
		return;
	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT) {
		if (stype == IEEE80211_STYPE_AUTH) {
			u8 body[6] = { 0, 0, 2, 0, 0, 0 };

			ap->auths++;
			if (af->len >= 30 && get_unaligned_le16(d + 24) ==
						     WLAN_AUTH_SAE) {
				/* SAE: the AP's commit (group 19, scalar,
				 * element) or confirm (send-confirm,
				 * confirm) for the transaction the client
				 * sent; the content is the supplicant's */
				u8 sae[6 + 2 + 96];
				u16 trans = get_unaligned_le16(d + 26);
				int n = trans == 1 ? 6 + 2 + 96 : 6 + 2 + 32;

				memset(sae, 0x5a, sizeof(sae));
				put_unaligned_le16(WLAN_AUTH_SAE, sae);
				put_unaligned_le16(trans, sae + 2);
				put_unaligned_le16(0, sae + 4);
				put_unaligned_le16(trans == 1 ? 19 : 1, sae + 6);
				ap_send_mgmt(ap, IEEE80211_STYPE_AUTH, h->addr2,
					     sae, n);
				return;
			}
			ap_send_mgmt(ap, IEEE80211_STYPE_AUTH, h->addr2, body, 6);
		} else if (stype == IEEE80211_STYPE_ASSOC_REQ ||
			   stype == IEEE80211_STYPE_REASSOC_REQ) {
			u8 body[768];
			int n;

			ap->assocs++;
			put_unaligned_le16(WLAN_CAPABILITY_ESS |
						   WLAN_CAPABILITY_PRIVACY |
						   WLAN_CAPABILITY_SHORT_SLOT_TIME,
					   body);
			put_unaligned_le16(0, body + 2);
			put_unaligned_le16(0xc001, body + 4);
			n = 6 + ap_ies(ap, body + 6, true);
			ap_send_mgmt(ap, stype == IEEE80211_STYPE_ASSOC_REQ ?
						 IEEE80211_STYPE_ASSOC_RESP :
						 IEEE80211_STYPE_REASSOC_RESP,
				     h->addr2, body, n);
		} else if (stype == IEEE80211_STYPE_DEAUTH ||
			   stype == IEEE80211_STYPE_DISASSOC) {
			u8 body[64];

			/* a protected one the station encrypted itself:
			 * decrypted and verified */
			if ((fc & IEEE80211_FCTL_PROTECTED) && !af->hw_key &&
			    ap_ccmp_decrypt(d, af->len, body, sizeof(body)) < 2)
				return;
			ap->deauths++;
			/* the agreements end with the station's leave (it
			 * sends no DELBA for them) */
			memset(g_ba, 0, sizeof(g_ba));
		} else if (stype == IEEE80211_STYPE_ACTION && af->len > 24) {
			static u8 body[512];
			const u8 *b = d + 24;
			int n = af->len - 24;

			if ((fc & IEEE80211_FCTL_PROTECTED) && !af->hw_key) {
				n = ap_ccmp_decrypt(d, af->len, body, sizeof(body));
				if (n < 0)
					return;
				b = body;
			} else if (fc & IEEE80211_FCTL_PROTECTED) {
				/* (the hardware encrypts: the IV the stack
				 * left room for, no MIC yet) */
				b += af->iv_len;
				n -= af->iv_len;
			}
			if (n >= 1 && b[0] == WLAN_CATEGORY_BACK)
				ap_handle_back(ap, h->addr2, b, n);
		}
		return;
	}
	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_CTL &&
	    stype == IEEE80211_STYPE_BACK_REQ) {
		const struct ieee80211_bar *bar = (const void *)d;
		int tid;

		if (af->len < (int)sizeof(*bar)) {
			ba_err("short BlockAckReq", -1);
			return;
		}
		tid = (le16_to_cpu(bar->control) & IEEE80211_BAR_CTRL_TID_INFO_MASK) >>
		      IEEE80211_BAR_CTRL_TID_INFO_SHIFT;
		if (!g_ba[tid].active) {
			ba_err("BlockAckReq without an agreement", tid);
			return;
		}
		g_ba[tid].win_start = le16_to_cpu(bar->start_seq_num) >> 4;
		g_ba[tid].bar_rx++;
		return;
	}
	if ((fc & IEEE80211_FCTL_FTYPE) != IEEE80211_FTYPE_DATA)
		return;
	if (stype == IEEE80211_STYPE_NULLFUNC ||
	    stype == IEEE80211_STYPE_QOS_NULLFUNC) {
		ap->null_rx++;
		return;
	}
	ap->data_rx++;
	if ((af->flags & IEEE80211_TX_CTL_AMPDU) && ieee80211_is_data_qos(h->frame_control))
		ap_ba_data(h);
	if ((fc & IEEE80211_FCTL_PROTECTED) && !af->hw_key) {
		/* encrypted by the stack: decrypted and verified */
		static u8 body[4096];

		if (ap_ccmp_decrypt(d, af->len, body, sizeof(body)) >= 0)
			ap->data_rx_protected++;
	} else if (fc & IEEE80211_FCTL_PROTECTED) {
		ap->data_rx_protected++;
	} else {
		int hl = ieee80211_hdrlen(h->frame_control);

		if (af->len >= hl + 8 && get_unaligned_be16(d + hl + 6) == ETH_P_PAE)
			ap->eapol_rx++;
	}
}

static void air_pump(void)
{
	for (;;) {
		struct air_frame *f;

		spin_lock_bh(&g_air_lock);
		f = g_air_head;
		if (f) {
			g_air_head = f->next;
			if (!g_air_head)
				g_air_tail = &g_air_head;
		}
		spin_unlock_bh(&g_air_lock);
		if (!f)
			break;
		ap_handle(f);
		kfree(f);
	}
}

/* Frames the driver pulls from its TXQs (the harness links with
 * --wrap=ieee80211_tx_dequeue). */
static void cs_note_mgmt(struct sk_buff *skb);
struct sk_buff *__real_ieee80211_tx_dequeue(struct ieee80211_hw *hw,
					    struct ieee80211_txq *txq);
struct sk_buff *__wrap_ieee80211_tx_dequeue(struct ieee80211_hw *hw,
					    struct ieee80211_txq *txq);
struct sk_buff *__wrap_ieee80211_tx_dequeue(struct ieee80211_hw *hw,
					    struct ieee80211_txq *txq)
{
	struct sk_buff *skb = __real_ieee80211_tx_dequeue(hw, txq);

	if (skb && g_d && hw == g_d->hw) {
		if (cs_trace)
			kprintf("  [cs] dequeued %u bytes (flags 0x%x)\n", skb->len,
				IEEE80211_SKB_CB(skb)->flags);
		/* (management frames of drivers with MMPDU TXQs come this
		 * way: recorded as the tx op records them) */
		cs_note_mgmt(skb);
		air_capture(skb);
	}
	return skb;
}

/* ===========================================================================
 * The record of the driver calls
 * ======================================================================== */

enum cs_kind {
	K_ADD_IF = 1, K_RM_IF, K_CONFIG, K_BSS_INFO, K_VIF_CFG, K_LINK_INFO,
	K_CONF_TX, K_ADD_CTX, K_RM_CTX, K_CHANGE_CTX, K_ASSIGN, K_UNASSIGN,
	K_STA_STATE, K_STA_ADD, K_STA_RM, K_SET_KEY, K_PREP_TX, K_COMPLETE_TX,
	K_HW_SCAN, K_SW_SCAN_START, K_SW_SCAN_DONE, K_TX_MGMT, K_START, K_STOP,
	K_NUM
};

static const char *const g_kind_name[K_NUM] = {
	"?", "add_interface", "remove_interface", "config",
	"bss_info_changed", "vif_cfg_changed", "link_info_changed", "conf_tx",
	"add_chanctx", "remove_chanctx", "change_chanctx",
	"assign_vif_chanctx", "unassign_vif_chanctx", "sta_state", "sta_add",
	"sta_remove", "set_key", "mgd_prepare_tx", "mgd_complete_tx",
	"hw_scan", "sw_scan_start", "sw_scan_complete", "tx(mgmt)", "start",
	"stop",
};

/* what the link (and the AP station) lacked at the call */
#define M_EDCA BIT(0) /* sane EDCA parameters of every AC since the open */
#define M_BASIC BIT(1)
#define M_BI BIT(2)
#define M_BSSID BIT(3)
#define M_DTIM BIT(4)
#define M_AID BIT(5)
#define M_ASSOC BIT(6)
#define M_QOS BIT(7)
#define M_CHAN BIT(8) /* the radio not on the AP's channel */
#define M_STA_RATES BIT(9)
#define M_STA_HT BIT(10)
#define M_STA_VHT BIT(11)
#define M_STA_HE BIT(12)
#define M_SSID BIT(13)
#define M_LINK (M_EDCA | M_BASIC | M_BI | M_BSSID)

/* the interface-wide flags (vif_cfg_changed), the rest is per link */
#define CS_VIF_CFG_FLAGS                                                  \
	(BSS_CHANGED_ASSOC | BSS_CHANGED_IDLE | BSS_CHANGED_PS |          \
	 BSS_CHANGED_IBSS | BSS_CHANGED_ARP_FILTER | BSS_CHANGED_SSID |   \
	 BSS_CHANGED_MLD_VALID_LINKS | BSS_CHANGED_MLD_TTLM)

struct cs_rec {
	u8 kind;
	u64 changed; /* flags; STA_STATE old<<8|new; SET_KEY cmd; TX stype */
	u16 ac;
	struct ieee80211_tx_queue_params p;
	u32 missing;
	u16 freq;
	int ret;
	bool pairwise;
};

static struct cs_rec g_rec[4096];
static int g_nrec;
static DEFINE_SPINLOCK(g_rec_lock);
static struct ieee80211_ops g_ops;
static const struct ieee80211_ops *g_orig;
static struct ieee80211_vif *g_vif; /* the client interface */
static struct ieee80211_tx_queue_params g_txq[IEEE80211_NUM_ACS];
static bool g_txq_set[IEEE80211_NUM_ACS];
static int g_bad_edca;

static bool cw_ok(u16 cw)
{
	return cw && cw <= 32767 && !(cw & (cw + 1));
}

/* Whether the stack hands the driver EDCA parameters at all: not with
 * fewer hardware queues than ACs or without conf_tx (b43 on BCM4331). */
static bool cs_wmm(void)
{
	struct ieee80211_hw *hw = g_d ? g_d->hw : NULL;

	return hw && hw->queues >= IEEE80211_NUM_ACS &&
	       hw_to_local(hw)->ops->conf_tx;
}

static bool edca_ok(const struct ieee80211_tx_queue_params *p)
{
	return cw_ok(p->cw_min) && cw_ok(p->cw_max) && p->cw_min <= p->cw_max &&
	       p->aifs >= 1 && p->aifs <= 15;
}

static bool hw_band_has(enum nl80211_band band, int what)
{
	const struct ieee80211_supported_band *sb = g_d->hw->wiphy->bands[band];

	if (!sb)
		return false;
	switch (what) {
	case 0:
		return sb->ht_cap.ht_supported;
	case 1:
		return sb->vht_cap.vht_supported;
	default:
		return ieee80211_get_he_iftype_cap(sb, NL80211_IFTYPE_STATION) != NULL;
	}
}

static u32 link_missing(struct ieee80211_sta *pubsta)
{
	struct ieee80211_vif *vif = g_vif;
	struct ieee80211_bss_conf *c;
	struct cs_ap *ap = g_ap;
	u32 m = 0;

	if (!vif || !ap)
		return 0;
	c = &vif->bss_conf;
	for (int ac = 0; cs_wmm() && ac < IEEE80211_NUM_ACS; ac++)
		if (!g_txq_set[ac] || !edca_ok(&g_txq[ac]))
			m |= M_EDCA;
	if (!c->basic_rates)
		m |= M_BASIC;
	if (!c->beacon_int)
		m |= M_BI;
	if (!c->bssid || !ether_addr_equal(c->bssid, ap->addr))
		m |= M_BSSID;
	if (!c->dtim_period)
		m |= M_DTIM;
	if (!vif->cfg.aid)
		m |= M_AID;
	if (!vif->cfg.assoc)
		m |= M_ASSOC;
	if (!c->qos && cs_wmm()) /* (QoS stays off without WMM queues) */
		m |= M_QOS;
	if (!vif->cfg.ssid_len)
		m |= M_SSID;
	if (radio_freq() != ap->freq)
		m |= M_CHAN;
	if (pubsta) {
		enum nl80211_band band = ap->five_ghz ? NL80211_BAND_5GHZ :
							NL80211_BAND_2GHZ;
		const struct ieee80211_link_sta *ls = &pubsta->deflink;

		if (!ls->supp_rates[band])
			m |= M_STA_RATES;
		if (hw_band_has(band, 0) && !ls->ht_cap.ht_supported)
			m |= M_STA_HT;
		if (ap->five_ghz && hw_band_has(band, 1) &&
		    !ls->vht_cap.vht_supported)
			m |= M_STA_VHT;
		if (ap->five_ghz && hw_band_has(band, 2) && !ls->he_cap.has_he)
			m |= M_STA_HE;
	}
	return m;
}

static struct cs_rec *rec(u8 kind, struct ieee80211_sta *sta)
{
	struct cs_rec *r;

	spin_lock_bh(&g_rec_lock);
	r = &g_rec[g_nrec < (int)ARRAY_SIZE(g_rec) ? g_nrec++ :
		   (int)ARRAY_SIZE(g_rec) - 1];
	memset(r, 0, sizeof(*r));
	r->kind = kind;
	spin_unlock_bh(&g_rec_lock);
	r->missing = link_missing(sta);
	r->freq = radio_freq();
	return r;
}

static void rec_trace(const struct cs_rec *r)
{
	if (cs_trace)
		kprintf("  [cs] %lu %-20s 0x%llx missing 0x%x freq %u\n", jiffies,
			g_kind_name[r->kind], (unsigned long long)r->changed,
			r->missing, r->freq);
}

static bool is_client(struct ieee80211_vif *vif)
{
	return vif && vif->type == NL80211_IFTYPE_STATION && !vif->p2p;
}

static void cs_note_mgmt(struct sk_buff *skb)
{
	struct ieee80211_hdr *h = (void *)skb->data;
	struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

	if (!(info->flags & IEEE80211_TX_CTL_HW_80211_ENCAP) &&
	    skb->len >= 24 && ieee80211_is_mgmt(h->frame_control) &&
	    !ieee80211_is_probe_req(h->frame_control)) {
		struct cs_rec *r = rec(K_TX_MGMT, NULL);

		r->changed = le16_to_cpu(h->frame_control) & IEEE80211_FCTL_STYPE;
		rec_trace(r);
	}
}

static void w_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *c,
		 struct sk_buff *skb)
{
	cs_note_mgmt(skb);
	air_capture(skb);
	g_orig->tx(hw, c, skb);
}

static int w_start(struct ieee80211_hw *hw)
{
	rec(K_START, NULL);
	return g_orig->start(hw);
}

static void w_stop(struct ieee80211_hw *hw, bool suspend)
{
	rec(K_STOP, NULL);
	g_orig->stop(hw, suspend);
}

static int w_add_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	if (is_client(vif)) {
		g_vif = vif;
		memset(g_txq_set, 0, sizeof(g_txq_set));
	}
	rec_trace(rec(K_ADD_IF, NULL));
	return g_orig->add_interface(hw, vif);
}

static void w_remove_interface(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif)
{
	rec_trace(rec(K_RM_IF, NULL));
	g_orig->remove_interface(hw, vif);
	if (vif == g_vif)
		g_vif = NULL;
}

static int w_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	struct cs_rec *r = rec(K_CONFIG, NULL);

	r->changed = changed;
	rec_trace(r);
	return r->ret = g_orig->config(hw, radio_idx, changed);
}

static void w_bss_info_changed(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif,
			       struct ieee80211_bss_conf *info, u64 changed)
{
	if (is_client(vif)) {
		struct cs_rec *r = rec(K_BSS_INFO, NULL);

		r->changed = changed;
		rec_trace(r);
	}
	g_orig->bss_info_changed(hw, vif, info, changed);
}

static void w_vif_cfg_changed(struct ieee80211_hw *hw,
			      struct ieee80211_vif *vif, u64 changed)
{
	if (is_client(vif)) {
		struct cs_rec *r = rec(K_VIF_CFG, NULL);

		r->changed = changed;
		rec_trace(r);
	}
	g_orig->vif_cfg_changed(hw, vif, changed);
}

static void w_link_info_changed(struct ieee80211_hw *hw,
				struct ieee80211_vif *vif,
				struct ieee80211_bss_conf *info, u64 changed)
{
	if (is_client(vif)) {
		struct cs_rec *r = rec(K_LINK_INFO, NULL);

		r->changed = changed;
		rec_trace(r);
	}
	g_orig->link_info_changed(hw, vif, info, changed);
}

static int w_conf_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     unsigned int link_id, u16 ac,
		     const struct ieee80211_tx_queue_params *params)
{
	if (is_client(vif)) {
		struct cs_rec *r;

		if (ac < IEEE80211_NUM_ACS) {
			g_txq[ac] = *params;
			g_txq_set[ac] = true;
		}
		if (!edca_ok(params)) {
			kprintf("  conf_tx AC %u with invalid EDCA parameters: cw %u/%u aifs %u\n",
				ac, params->cw_min, params->cw_max, params->aifs);
			g_bad_edca++;
		}
		r = rec(K_CONF_TX, NULL);
		r->ac = ac;
		r->p = *params;
		rec_trace(r);
	}
	return g_orig->conf_tx(hw, vif, link_id, ac, params);
}

static int w_add_chanctx(struct ieee80211_hw *hw,
			 struct ieee80211_chanctx_conf *ctx)
{
	struct cs_rec *r = rec(K_ADD_CTX, NULL);

	r->freq = ctx->def.chan ? ctx->def.chan->center_freq : 0;
	rec_trace(r);
	r->ret = g_orig->add_chanctx(hw, ctx);
	return r->ret;
}

static void w_remove_chanctx(struct ieee80211_hw *hw,
			     struct ieee80211_chanctx_conf *ctx)
{
	rec_trace(rec(K_RM_CTX, NULL));
	g_orig->remove_chanctx(hw, ctx);
}

static void w_change_chanctx(struct ieee80211_hw *hw,
			     struct ieee80211_chanctx_conf *ctx, u32 changed)
{
	struct cs_rec *r = rec(K_CHANGE_CTX, NULL);

	r->changed = changed;
	rec_trace(r);
	g_orig->change_chanctx(hw, ctx, changed);
}

static int w_assign(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		    struct ieee80211_bss_conf *link_conf,
		    struct ieee80211_chanctx_conf *ctx)
{
	struct cs_rec *r = rec(K_ASSIGN, NULL);

	r->freq = ctx->def.chan ? ctx->def.chan->center_freq : 0;
	rec_trace(r);
	return r->ret = g_orig->assign_vif_chanctx(hw, vif, link_conf, ctx);
}

static void w_unassign(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		       struct ieee80211_bss_conf *link_conf,
		       struct ieee80211_chanctx_conf *ctx)
{
	rec_trace(rec(K_UNASSIGN, NULL));
	g_orig->unassign_vif_chanctx(hw, vif, link_conf, ctx);
}

/* A transmit hold of the deauthentication request still on (tx_hold). */
static bool g_tx_held;

static void tx_release(void)
{
	if (g_tx_held) {
		g_tx_held = false;
		g_d->tx_hold(g_d->ctx, false);
	}
}

static int w_sta_state(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		       struct ieee80211_sta *sta,
		       enum ieee80211_sta_state old_state,
		       enum ieee80211_sta_state new_state)
{
	struct cs_rec *r = rec(K_STA_STATE, sta);

	/* the station's keys are gone by now, the station itself not yet:
	 * the held transmit path runs here (a frame still queued in the
	 * driver that names a freed key shows) */
	if (old_state == IEEE80211_STA_NONE &&
	    new_state == IEEE80211_STA_NOTEXIST)
		tx_release();

	r->changed = (u64)old_state << 8 | new_state;
	rec_trace(r);
	return r->ret = g_orig->sta_state(hw, vif, sta, old_state, new_state);
}

static int w_sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     struct ieee80211_sta *sta)
{
	struct cs_rec *r = rec(K_STA_ADD, sta);

	rec_trace(r);
	return r->ret = g_orig->sta_add(hw, vif, sta);
}

static int w_sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_sta *sta)
{
	struct cs_rec *r = rec(K_STA_RM, sta);

	rec_trace(r);
	return r->ret = g_orig->sta_remove(hw, vif, sta);
}

static int w_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
		     struct ieee80211_vif *vif, struct ieee80211_sta *sta,
		     struct ieee80211_key_conf *key)
{
	struct cs_rec *r = rec(K_SET_KEY, sta);

	r->changed = cmd;
	r->pairwise = !!(key->flags & IEEE80211_KEY_FLAG_PAIRWISE);
	rec_trace(r);
	r->ret = g_orig->set_key(hw, cmd, vif, sta, key);
	if (cs_trace)
		kprintf("  [cs]   set_key -> %d\n", r->ret);
	return r->ret;
}

static void w_prepare_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 struct ieee80211_prep_tx_info *info)
{
	struct cs_rec *r = rec(K_PREP_TX, NULL);

	r->changed = info->subtype;
	rec_trace(r);
	g_orig->mgd_prepare_tx(hw, vif, info);
}

static void w_complete_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			  struct ieee80211_prep_tx_info *info)
{
	struct cs_rec *r = rec(K_COMPLETE_TX, NULL);

	r->changed = info->subtype;
	rec_trace(r);
	g_orig->mgd_complete_tx(hw, vif, info);
}

static int w_hw_scan(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		     struct ieee80211_scan_request *req)
{
	struct cs_rec *r = rec(K_HW_SCAN, NULL);

	rec_trace(r);
	r->ret = g_orig->hw_scan(hw, vif, req);
	if (!r->ret)
		WRITE_ONCE(g_hw_scan_pending, true);
	return r->ret;
}

static void w_sw_scan_start(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    const u8 *mac)
{
	rec_trace(rec(K_SW_SCAN_START, NULL));
	g_orig->sw_scan_start(hw, vif, mac);
}

static void w_sw_scan_complete(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif)
{
	rec_trace(rec(K_SW_SCAN_DONE, NULL));
	g_orig->sw_scan_complete(hw, vif);
}

#define WRAP(op, fn)                                                      \
	do {                                                              \
		if (g_orig->op)                                           \
			g_ops.op = fn;                                    \
	} while (0)

int cs_mark(void)
{
	return g_nrec;
}

void cs_dump(int from)
{
	for (int i = from; i < g_nrec; i++) {
		const struct cs_rec *r = &g_rec[i];

		if (r->kind == K_CONF_TX)
			kprintf("    %3d %-20s ac %u cw %u/%u aifs %u (missing 0x%x)\n",
				i, g_kind_name[r->kind], r->ac, r->p.cw_min,
				r->p.cw_max, r->p.aifs, r->missing);
		else
			kprintf("    %3d %-20s 0x%llx missing 0x%x freq %u ret %d\n",
				i, g_kind_name[r->kind],
				(unsigned long long)r->changed, r->missing,
				r->freq, r->ret);
	}
}

int cs_count(int from, const char *kind)
{
	int n = 0;

	for (int i = from; i < g_nrec; i++)
		if (!strcmp(g_kind_name[g_rec[i].kind], kind))
			n++;
	return n;
}

const unsigned char *cs_sta_addr(void)
{
	return g_d->ndev->dev_addr;
}

/* ===========================================================================
 * The simulation
 * ======================================================================== */

void cs_run_ms(int ms)
{
	for (int t = 0; t < ms; t += 5) {
		msleep(1);
		wl_host_tick(5);
		if (g_d->pump)
			g_d->pump(g_d->ctx);
		air_pump();
		if (READ_ONCE(g_hw_scan_pending)) {
			/* both access points answer the probes of the
			 * scan, then the firmware ends it */
			WRITE_ONCE(g_hw_scan_pending, false);
			if (cs_can_use(&cs_ap24))
				ap_beacon(&cs_ap24, true, g_d->ndev->dev_addr);
			if (cs_can_use(&cs_ap5))
				ap_beacon(&cs_ap5, true, g_d->ndev->dev_addr);
			if (g_d->scan_done)
				g_d->scan_done(g_d->ctx);
		}
		/* the access points beacon (100 TU, DTIM period 2); the
		 * radio hears the one on its channel (all of them while it
		 * is on none).  The interval runs on the clock the
		 * stack's and the drivers' timers run on: the timer
		 * wheel's simulated ticks (a scan's channel dwell, beacon
		 * loss and link watchdogs), as the AP's TSF does. */
		if (timer_ticks() - g_last_beacon_tick >= timer_ms_to_ticks(102)) {
			u16 f = radio_freq();

			if (cs_trace)
				kprintf("  [cs] beacons at %lu (radio on %u MHz)\n",
					jiffies, f);
			g_last_beacon_tick = timer_ticks();
			if (cs_can_use(&cs_ap24) && (!f || f == cs_ap24.freq))
				ap_beacon(&cs_ap24, false, NULL);
			if (cs_can_use(&cs_ap5) && (!f || f == cs_ap5.freq))
				ap_beacon(&cs_ap5, false, NULL);
		}
		if (g_d->pump)
			g_d->pump(g_d->ctx);
		air_pump();
	}
}

/* Wait (up to ms) for an nl80211 message `cmd' on `port'. */
static int wait_ev(u32 port, u8 cmd, int ms, u8 *out, size_t outlen)
{
	static u8 ev[65536];

	for (int t = 0; t < ms; t += 5) {
		int n;

		while ((n = hn_recv(port, ev, sizeof(ev))) > 0) {
			const struct nlmsghdr *nlh = (const void *)ev;
			int rem = n;

			for (; nlmsg_ok(nlh, rem); nlh = nlmsg_next(nlh, &rem)) {
				if (nlh->nlmsg_type != g_nl80211_id ||
				    gcmd(nlh) != cmd)
					continue;
				if (out)
					memcpy(out, nlh,
					       min_t(size_t, nlh->nlmsg_len, outlen));
				return 0;
			}
		}
		cs_run_ms(5);
	}
	return -ETIME;
}

int cs_can_use(const struct cs_ap *ap)
{
	return g_d->hw->wiphy->bands[ap->five_ghz ? NL80211_BAND_5GHZ :
						    NL80211_BAND_2GHZ] != NULL;
}

static int fw_errors(void)
{
	return g_d->fw_errors ? g_d->fw_errors(g_d->ctx) : 0;
}

static void if_up(bool up)
{
	rtnl_lock();
	T_EQ(dev_change_flags(g_d->ndev, up ? IFF_UP : 0), 0);
	rtnl_unlock();
}

void cs_attach(struct cs_dev *d)
{
	struct ieee80211_local *local = hw_to_local(d->hw);
	bool was_up = d->ndev->flags & IFF_UP;

	g_d = d;
	g_local = local;
	g_addba_mode = CS_ADDBA_ACCEPT;
	g_addba_req_total = g_delba_total = g_ba_err = 0;
	if (iwlh_getenv && iwlh_getenv("CS_TRACE"))
		cs_trace = 1;
	g_ap = NULL;
	g_nrec = 0;
	g_bad_edca = 0;
	g_vif = NULL;
	if (was_up)
		if_up(false);
	g_orig = local->ops;
	g_ops = *g_orig;
	g_ops.tx = w_tx;
	g_ops.start = w_start;
	g_ops.stop = w_stop;
	g_ops.add_interface = w_add_interface;
	g_ops.remove_interface = w_remove_interface;
	g_ops.config = w_config;
	WRAP(bss_info_changed, w_bss_info_changed);
	WRAP(vif_cfg_changed, w_vif_cfg_changed);
	WRAP(link_info_changed, w_link_info_changed);
	WRAP(conf_tx, w_conf_tx);
	WRAP(add_chanctx, w_add_chanctx);
	WRAP(remove_chanctx, w_remove_chanctx);
	WRAP(change_chanctx, w_change_chanctx);
	WRAP(assign_vif_chanctx, w_assign);
	WRAP(unassign_vif_chanctx, w_unassign);
	WRAP(sta_state, w_sta_state);
	WRAP(sta_add, w_sta_add);
	WRAP(sta_remove, w_sta_remove);
	WRAP(set_key, w_set_key);
	WRAP(mgd_prepare_tx, w_prepare_tx);
	WRAP(mgd_complete_tx, w_complete_tx);
	WRAP(hw_scan, w_hw_scan);
	WRAP(sw_scan_start, w_sw_scan_start);
	WRAP(sw_scan_complete, w_sw_scan_complete);
	local->ops = &g_ops;

	if (!g_port) {
		struct nlb b;

		g_port = hn_open(1);
		g_events = hn_open(1);
		g_owner = hn_open(1);
		nlb_start(&b, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
		nlb_put(&b, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
		T_EQ(nl_req(g_port, &b, resolve_cb, NULL), 0);
		T_ASSERT(g_grp_scan && g_grp_mlme);
		hn_join(g_events, g_grp_scan);
		hn_join(g_events, g_grp_mlme);
	}
	hn_drain(g_events);
	hn_drain(g_owner);
	/* the open, recorded: the default EDCA parameters of every AC */
	if_up(true);
	cs_run_ms(20);
	if (!g_vif ||
	    cs_count(0, "conf_tx") < (cs_wmm() ? IEEE80211_NUM_ACS : 0)) {
		kprintf("  %s: interface open without EDCA defaults:\n", d->name);
		cs_dump(0);
	}
	T_ASSERT(g_vif);
	for (int ac = 0; cs_wmm() && ac < IEEE80211_NUM_ACS; ac++)
		T_ASSERT(g_txq_set[ac] && edca_ok(&g_txq[ac]));
	if (!cs_wmm())
		T_EQ(cs_count(0, "conf_tx"), 0);
	T_EQ(g_bad_edca, 0);
	T_EQ(fw_errors(), 0);
}

void cs_detach(void)
{
	if (!g_d)
		return;
	air_pump();
	hw_to_local(g_d->hw)->ops = g_orig;
	g_d = NULL;
	g_ap = NULL;
}

int cs_scan(void)
{
	struct nlb b;
	struct nlattr *n;
	int ret, i = 0;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "", 0);
	nlb_nest_end(&b, n);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
	if (cs_can_use(&cs_ap24))
		nlb_u32(&b, (u16)++i, cs_ap24.freq);
	if (cs_can_use(&cs_ap5))
		nlb_u32(&b, (u16)++i, cs_ap5.freq);
	nlb_nest_end(&b, n);
	hn_drain(g_events);
	ret = nl_req(g_port, &b, NULL, NULL);
	if (ret)
		return ret;
	return wait_ev(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 5000, NULL, 0);
}

int cs_scan_all(int n_ssids, u32 flags)
{
	struct nlb b;
	struct nlattr *n;
	int ret;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	if (n_ssids) {
		n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
		if (n_ssids > 1)
			nlb_put(&b, 1, "a hidden network", 16);
		nlb_put(&b, (u16)n_ssids, "", 0);
		nlb_nest_end(&b, n);
	}
	if (flags)
		nlb_u32(&b, NL80211_ATTR_SCAN_FLAGS, flags);
	hn_drain(g_events);
	ret = nl_req(g_port, &b, NULL, NULL);
	if (ret)
		return ret;
	return wait_ev(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 5000, NULL, 0);
}

/* ---- the steps of a connection (as wpa_supplicant makes them) ---- */

static void do_connect(struct cs_ap *ap)
{
	static const u8 rsn[] = { 0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
				  0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				  0x00, 0x0f, 0xac, 0x02, 0x00, 0x00 };
	/* WPA3-Personal: AKM SAE, MFP capable and required */
	static const u8 rsn_sae[] = { 0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac,
				      0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
				      0x01, 0x00, 0x00, 0x0f, 0xac, 0x08, 0xc0,
				      0x00 };
	u32 ciph = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_PSK;
	u8 ev[2048];
	struct nlb b;
	int ret;

	/* SAE: the commit (transaction 1), the AP's commit up to the
	 * supplicant, the confirm (transaction 2), the AP's confirm: then
	 * authenticated (the elements are the supplicant's business) */
	for (int trans = 1; trans <= (g_sae ? 2 : 1); trans++) {
		u8 sae[4 + 2 + 96];

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_AUTHENTICATE);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
		nlb_put(&b, NL80211_ATTR_MAC, ap->addr, ETH_ALEN);
		nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, ap->freq);
		nlb_put(&b, NL80211_ATTR_SSID, ap->ssid, (int)strlen(ap->ssid));
		if (g_sae) {
			memset(sae, 0xa5, sizeof(sae));
			put_unaligned_le16((u16)trans, sae);
			put_unaligned_le16(0, sae + 2);
			put_unaligned_le16(trans == 1 ? 19 : 1, sae + 4);
			nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_SAE);
			nlb_put(&b, NL80211_ATTR_SAE_DATA, sae,
				trans == 1 ? 4 + 2 + 96 : 4 + 2 + 32);
		} else {
			nlb_u32(&b, NL80211_ATTR_AUTH_TYPE,
				NL80211_AUTHTYPE_OPEN_SYSTEM);
		}
		hn_drain(g_events);
		ret = nl_req(g_port, &b, NULL, NULL);
		if (ret)
			kprintf("  AUTHENTICATE: %d\n", ret);
		T_EQ(ret, 0);
		ret = wait_ev(g_events, NL80211_CMD_AUTHENTICATE, 3000, ev,
			      sizeof(ev));
		if (ret) {
			kprintf("  no authentication (AP saw %d auth frames):\n",
				ap->auths);
			cs_dump(0);
		}
		T_EQ(ret, 0);
		T_EQ(fw_errors(), 0);
	}
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_ASSOCIATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap->addr, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, ap->freq);
	nlb_put(&b, NL80211_ATTR_SSID, ap->ssid, (int)strlen(ap->ssid));
	if (g_sae) {
		akm = WLAN_AKM_SUITE_SAE;
		nlb_put(&b, NL80211_ATTR_IE, rsn_sae, sizeof(rsn_sae));
		nlb_u32(&b, NL80211_ATTR_USE_MFP, NL80211_MFP_REQUIRED);
	} else {
		nlb_put(&b, NL80211_ATTR_IE, rsn, sizeof(rsn));
	}
	nlb_u32(&b, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
	nlb_put(&b, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &ciph, 4);
	nlb_u32(&b, NL80211_ATTR_CIPHER_SUITE_GROUP, ciph);
	nlb_put(&b, NL80211_ATTR_AKM_SUITES, &akm, 4);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT_OVER_NL80211);
	nlb_flag(&b, NL80211_ATTR_SOCKET_OWNER);
	ret = nl_req(g_owner, &b, NULL, NULL);
	if (ret)
		kprintf("  ASSOCIATE: %d\n", ret);
	T_EQ(ret, 0);
	ret = wait_ev(g_events, NL80211_CMD_CONNECT, 3000, ev, sizeof(ev));
	if (ret) {
		kprintf("  no association (AP saw %d association requests):\n",
			ap->assocs);
		cs_dump(0);
	}
	T_EQ(ret, 0);
	T_EQ(nla_get_u16(gattr((void *)ev, NL80211_ATTR_STATUS_CODE)), 0);
	T_EQ(fw_errors(), 0);
	T_ASSERT(netif_carrier_ok(g_d->ndev));
}

/* EAPOL message 1 from the AP to the supplicant over the control port,
 * message 2 back through the driver. */
static void eapol_exchange(struct cs_ap *ap)
{
	u8 ev[1024];
	u8 body[99];
	struct nlb b;
	int before = ap->eapol_rx;

	hn_drain(g_owner);
	ap_send_data(ap, true);
	T_EQ(wait_ev(g_owner, NL80211_CMD_CONTROL_PORT_FRAME, 1000, ev,
		     sizeof(ev)), 0);
	memset(body, 0, sizeof(body));
	body[0] = 2;
	body[1] = 3;
	put_unaligned_be16(95, body + 2);
	body[4] = 2;
	put_unaligned_be16(0x010a, body + 5);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONTROL_PORT_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_FRAME, body, sizeof(body));
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_put(&b, NL80211_ATTR_MAC, ap->addr, ETH_ALEN);
	T_EQ(nl_req(g_owner, &b, NULL, NULL), 0);
	for (int t = 0; t < 1000 && ap->eapol_rx == before; t += 5)
		cs_run_ms(5);
	if (ap->eapol_rx == before)
		kprintf("  EAPOL message 2 never reached the air (%d frames)\n",
			cs_air_frames);
	T_ASSERT(ap->eapol_rx > before);
}

static void new_key_cipher(const u8 *mac, u8 idx, const u8 *key, u32 cipher)
{
	struct nlb b;
	struct nlattr *k;
	int ret;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	if (mac)
		nlb_put(&b, NL80211_ATTR_MAC, mac, ETH_ALEN);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, key, 16);
	nlb_u32(&b, NL80211_KEY_CIPHER, cipher);
	nlb_u8(&b, NL80211_KEY_IDX, idx);
	nlb_put(&b, NL80211_KEY_SEQ, "\0\0\0\0\0\0", 6);
	/* (the integrity group key: the default management key) */
	nlb_flag(&b, cipher == WLAN_CIPHER_SUITE_AES_CMAC ?
			     NL80211_KEY_DEFAULT_MGMT : NL80211_KEY_DEFAULT);
	nlb_nest_end(&b, k);
	ret = nl_req(g_port, &b, NULL, NULL);
	if (ret)
		kprintf("  NEW_KEY %u: %d\n", idx, ret);
	T_EQ(ret, 0);
	/* the AP holds the same key */
	ap_key_set(mac != NULL, idx, key, cipher);
}

static void new_key(const u8 *mac, u8 idx, const u8 *key)
{
	new_key_cipher(mac, idx, key, WLAN_CIPHER_SUITE_CCMP);
}

static void authorize(const u8 *ap)
{
	struct nl80211_sta_flag_update fl = {
		.mask = BIT(NL80211_STA_FLAG_AUTHORIZED),
		.set = BIT(NL80211_STA_FLAG_AUTHORIZED),
	};
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_STA_FLAGS2, &fl, sizeof(fl));
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void sta_send_ip(int len)
{
	net_device_t *dev = g_d->ndev;
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 14 + 256);
	u8 *p;

	T_ASSERT(skb);
	skb_reserve(skb, 256);
	p = skb_put(skb, (unsigned int)len + 14);
	memset(p, 0, (size_t)len + 14);
	memcpy(p, g_ap->addr, ETH_ALEN);
	memcpy(p + 6, dev->dev_addr, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	p[14] = 0x45;
	put_unaligned_be16((u16)len, p + 16);
	p[22] = 64;
	p[23] = 17;
	skb->dev = dev;
	skb->protocol = ETH_P_IP;
	dev->xmit(skb, dev);
}

static void deauth(const u8 *ap)
{
	struct nlb b;
	int ret;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEAUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_REASON_CODE, WLAN_REASON_DEAUTH_LEAVING);
	/* the socket that owns the connection (the others get -EPERM) */
	if (g_d->tx_hold) {
		g_d->tx_hold(g_d->ctx, true);
		g_tx_held = true;
	}
	ret = nl_req(g_owner, &b, NULL, NULL);
	tx_release();
	T_EQ(ret, 0);
	ret = wait_ev(g_events, NL80211_CMD_DISCONNECT, 3000, NULL, 0);
	T_EQ(ret, 0);
}

/* ---- the checks ---- */

static int find(int from, u8 kind, u64 changed_all, int ac)
{
	for (int i = from < 0 ? 0 : from; i < g_nrec; i++) {
		const struct cs_rec *r = &g_rec[i];

		if (r->kind != kind)
			continue;
		if (kind == K_STA_STATE || kind == K_SET_KEY ?
			    r->changed != changed_all :
			    (r->changed & changed_all) != changed_all)
			continue;
		if (ac >= 0 && r->ac != ac)
			continue;
		return i;
	}
	return -1;
}

/* the first notification (bss_info_changed, or vif_cfg_changed /
 * link_info_changed) carrying all of `flags' */
static int find_notify(int from, u64 flags)
{
	int a = find(from, K_BSS_INFO, flags, -1);
	int b = -1;

	if (flags & CS_VIF_CFG_FLAGS)
		b = find(from, K_VIF_CFG, flags & CS_VIF_CFG_FLAGS, -1);
	else
		b = find(from, K_LINK_INFO, flags, -1);
	if (a < 0)
		return b;
	if (b < 0)
		return a;
	return min(a, b);
}

static const char *g_fail;

static bool need(bool cond, const char *what)
{
	if (!cond && !g_fail)
		g_fail = what;
	return cond;
}

static bool lacks_none(int i, u32 mask, const char *what)
{
	if (i < 0)
		return need(false, what);
	if (g_rec[i].missing & mask) {
		kprintf("  record %d (%s): lacks 0x%x\n", i,
			g_kind_name[g_rec[i].kind], g_rec[i].missing & mask);
		return need(false, what);
	}
	return true;
}

static int g_auth_mark;

static void check_connect(int from)
{
	bool sta_state = g_orig->sta_state != NULL;
	enum nl80211_band band;
	int bind, info, none, prep, auth, ac, assoc, vif, qos, k1, k2, authz;
	int auth_tx;

	g_fail = NULL;
	band = g_ap->five_ghz ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	(void)band;
	/* every EDCA set the driver got was sane */
	need(g_bad_edca == 0, "conf_tx with invalid EDCA parameters");
	/* the channel: a new context, or (emulated contexts) the radio
	 * retuned to the AP's channel; then BSSID/basic rates/beacon
	 * interval */
	if (!g_local->emulate_chanctx) {
		bind = find(g_auth_mark, K_ADD_CTX, 0, -1);
		lacks_none(bind, M_LINK, "add_chanctx with the link unconfigured");
		need(bind < 0 || g_rec[bind].freq == g_ap->freq,
		     "context on the wrong channel");
		if (bind >= 0) {
			int as = find(bind, K_ASSIGN, 0, -1);

			/* (the link's context pointer is set after it) */
			lacks_none(as, M_LINK,
				   "assign_vif_chanctx with the link unconfigured");
			need(as < 0 || g_rec[as].freq == g_ap->freq,
			     "link assigned a context on the wrong channel");
		}
	} else {
		bind = -1;
		for (int i = g_auth_mark; i < g_nrec; i++)
			if (g_rec[i].kind == K_CONFIG &&
			    (g_rec[i].changed & IEEE80211_CONF_CHANGE_CHANNEL) &&
			    g_rec[i].freq == g_ap->freq) {
				bind = i;
				break;
			}
		/* none when the radio was on the AP's channel already */
		if (bind >= 0)
			lacks_none(bind, M_LINK,
				   "config(CHANNEL) with the link unconfigured");
		else
			bind = g_auth_mark;
	}
	info = find_notify(bind, BSS_CHANGED_BSSID | BSS_CHANGED_BASIC_RATES |
				 BSS_CHANGED_BEACON_INT);
	lacks_none(info, M_LINK | M_CHAN, "BSSID/BASIC_RATES/BEACON_INT notification");
	if (sta_state) {
		none = info < 0 ? -1 :
		       find(info, K_STA_STATE,
			    IEEE80211_STA_NOTEXIST << 8 | IEEE80211_STA_NONE, -1);
		lacks_none(none, M_LINK | M_CHAN | M_STA_RATES,
			   "AP station NOTEXIST -> NONE");
	} else {
		none = info;
	}
	prep = none;
	if (g_orig->mgd_prepare_tx) {
		prep = none < 0 ? -1 : find(none, K_PREP_TX, 0, -1);
		need(prep >= 0, "mgd_prepare_tx before the authentication");
	}
	auth_tx = prep < 0 ? -1 : find(prep, K_TX_MGMT, IEEE80211_STYPE_AUTH, -1);
	lacks_none(auth_tx, M_LINK | M_CHAN,
		   "authentication frame (on the AP's channel)");
	if (sta_state) {
		auth = auth_tx < 0 ? -1 :
		       find(auth_tx, K_STA_STATE,
			    IEEE80211_STA_NONE << 8 | IEEE80211_STA_AUTH, -1);
		need(auth >= 0, "AP station NONE -> AUTH");
	} else {
		auth = auth_tx;
	}
	/* the AP's EDCA parameters (VO: aifs 2, cw 3/7), then the
	 * association; none without WMM queues */
	if (!cs_wmm()) {
		ac = auth;
		need(auth < 0 || find(auth, K_CONF_TX, 0, -1) < 0,
		     "no conf_tx without WMM queues");
	} else {
		ac = auth < 0 ? -1 : find(auth, K_CONF_TX, 0, IEEE80211_AC_VO);
		need(ac >= 0 && g_rec[ac].p.cw_min == 3 &&
		     g_rec[ac].p.cw_max == 7 && g_rec[ac].p.aifs == 2,
		     "the AP's EDCA parameters (conf_tx VO)");
	}
	if (ac >= 0 && cs_wmm()) {
		int be = find(auth, K_CONF_TX, 0, IEEE80211_AC_BE);

		need(be >= 0 && g_rec[be].p.cw_min == 15 &&
		     g_rec[be].p.cw_max == 1023 && g_rec[be].p.aifs == 3,
		     "the AP's EDCA parameters (conf_tx BE)");
	}
	if (sta_state || g_orig->sta_add) {
		assoc = ac < 0 ? -1 :
			sta_state ? find(ac, K_STA_STATE,
					 IEEE80211_STA_AUTH << 8 | IEEE80211_STA_ASSOC,
					 -1) :
				    find(ac, K_STA_ADD, 0, -1);
		lacks_none(assoc, M_LINK | M_CHAN | M_STA_RATES | M_STA_HT |
					  M_STA_VHT | M_STA_HE | M_AID | M_SSID,
			   "AP station associated (AUTH -> ASSOC / sta_add)");
		need(assoc < 0 || !g_rec[assoc].ret,
		     "the driver refused the station");
	} else {
		/* (a driver without station operations: ath5k, b43) */
		assoc = ac;
	}
	vif = assoc < 0 ? -1 : find_notify(assoc, BSS_CHANGED_ASSOC);
	lacks_none(vif, M_LINK | M_CHAN | M_DTIM | M_AID | M_ASSOC | M_QOS |
				M_SSID,
		   "ASSOC notification");
	qos = vif < 0 ? -1 : find_notify(vif, BSS_CHANGED_QOS);
	need(qos >= 0, "QOS notification at or after ASSOC");
	/* the keys after the association, the station authorized after
	 * them */
	k1 = vif < 0 ? -1 : find(vif, K_SET_KEY, SET_KEY, -1);
	k2 = k1 < 0 ? -1 : find(k1 + 1, K_SET_KEY, SET_KEY, -1);
	lacks_none(k1, M_ASSOC, "first key after the association");
	lacks_none(k2, M_ASSOC, "second key after the first");
	need(k1 < 0 || !g_rec[k1].ret || g_rec[k1].ret == -EOPNOTSUPP,
	     "set_key failed");
	need(k2 < 0 || !g_rec[k2].ret || g_rec[k2].ret == -EOPNOTSUPP,
	     "set_key failed");
	if (sta_state) {
		authz = k2 < 0 ? -1 :
			find(k2, K_STA_STATE,
			     IEEE80211_STA_ASSOC << 8 | IEEE80211_STA_AUTHORIZED,
			     -1);
		need(authz >= 0, "AP station authorized after the keys");
	}
	/* the AP's beacons heard: their (legacy) rate on the link */
	need(g_vif && g_vif->bss_conf.beacon_rate,
	     "no beacon rate on the link after the AP's beacons");
	/* one context, never removed while the connection lasts */
	need(find(from, K_RM_CTX, 0, -1) < 0 &&
	     find(from, K_UNASSIGN, 0, -1) < 0,
	     "channel context released during the connection");
	if (g_fail && g_vif) {
		struct ieee80211_link_data *l = &vif_to_sdata(g_vif)->deflink;

		kprintf("  link: have_beacon %d crc_valid %d bss %p bss rate %p\n",
			l->mgd.have_beacon, l->mgd.beacon_crc_valid, l->mgd.bss,
			l->mgd.bss ? ((struct ieee80211_bss *)l->mgd.bss->priv)->beacon_rate :
				     NULL);
	}
	if (g_fail) {
		kprintf("  %s: connection to %s: %s (bind %d info %d none %d prep %d auth %d ac %d assoc %d vif %d qos %d keys %d/%d)\n",
			g_d->name, g_ap->ssid, g_fail, bind, info, none, prep,
			auth, ac, assoc, vif, qos, k1, k2);
		cs_dump(from);
	}
	T_ASSERT(!g_fail);
}

static void check_disconnect(int from)
{
	bool sta_state = g_orig->sta_state != NULL;
	int prep, gone, keyoff, notify, edca, rel;

	g_fail = NULL;
	prep = from;
	if (g_orig->mgd_prepare_tx) {
		prep = find(from, K_PREP_TX, IEEE80211_STYPE_DEAUTH, -1);
		need(prep >= 0, "mgd_prepare_tx before the deauthentication");
	}
	if (sta_state)
		gone = find(prep, K_STA_STATE,
			    IEEE80211_STA_NONE << 8 | IEEE80211_STA_NOTEXIST, -1);
	else if (g_orig->sta_remove)
		gone = find(prep, K_STA_RM, 0, -1);
	else
		gone = prep; /* (no station operations: ath5k, b43) */
	need(gone >= 0, "AP station removed");
	/* the pairwise key goes before the station leaves ASSOC (when the
	 * driver holds one: none if it left the pairwise key to software) */
	keyoff = find(prep, K_SET_KEY, DISABLE_KEY, -1);
	while (keyoff >= 0 && !g_rec[keyoff].pairwise)
		keyoff = find(keyoff + 1, K_SET_KEY, DISABLE_KEY, -1);
	if (keyoff >= 0 && (sta_state || g_orig->sta_remove)) {
		int down = sta_state ?
			find(prep, K_STA_STATE,
			     IEEE80211_STA_ASSOC << 8 | IEEE80211_STA_AUTH, -1) :
			gone;

		need(down < 0 || keyoff < down,
		     "key removed after the station left ASSOC");
	}
	if (g_vif && (g_vif->driver_flags &
		      IEEE80211_VIF_REMOVE_AP_AFTER_DISASSOC)) {
		/* (the driver hears of the disassociation first; the
		 * AP's station is removed after it) */
		notify = find_notify(prep, BSS_CHANGED_ASSOC);
		need(notify >= 0 && (g_rec[notify].missing & M_ASSOC) &&
		     gone > notify,
		     "AP station removed after ASSOC was cleared (REMOVE_AP_AFTER_DISASSOC)");
		edca = gone < 0 ? -1 : find(gone, K_CONF_TX, 0, IEEE80211_AC_VO);
	} else {
		notify = gone < 0 ? -1 : find_notify(gone, BSS_CHANGED_ASSOC);
		need(notify >= 0 && (g_rec[notify].missing & M_ASSOC),
		     "ASSOC cleared after the station went");
		edca = notify < 0 ? -1 :
		       find(notify, K_CONF_TX, 0, IEEE80211_AC_VO);
	}
	need(edca >= 0 || !cs_wmm(),
	     "default EDCA parameters after the disassociation");
	if (!g_local->emulate_chanctx) {
		rel = find(prep, K_UNASSIGN, 0, -1);
		need(rel >= 0 && rel > notify,
		     "channel released after the disassociation");
		need(find(prep, K_RM_CTX, 0, -1) > rel, "context removed");
	}
	need(find(prep, K_SET_KEY, SET_KEY, -1) < 0, "key added at the disconnection");
	need(g_bad_edca == 0, "conf_tx with invalid EDCA parameters");
	if (g_fail) {
		kprintf("  %s: disconnection from %s: %s (prep %d gone %d key %d notify %d edca %d)\n",
			g_d->name, g_ap->ssid, g_fail, prep, gone, keyoff,
			notify, edca);
		cs_dump(from);
	}
	T_ASSERT(!g_fail);
}

int cs_can_sae(void)
{
	const struct wiphy *w = g_d->hw->wiphy;

	/* WPA3-Personal needs management frame protection: the integrity
	 * group cipher offered */
	for (int i = 0; i < w->n_cipher_suites; i++)
		if (w->cipher_suites[i] == WLAN_CIPHER_SUITE_AES_CMAC)
			return 1;
	return 0;
}

/* Decline/silent AP: a session the station starts on TID 0 (as its
 * rate control would) must hold nothing back -- data flows while the
 * request is pending and after it ended (at once when declined, by the
 * response timer of HZ when unanswered), the TID's TXQ runs, no session
 * is left. */
static void ba_no_agreement_check(struct cs_ap *ap)
{
	struct ieee80211_txq *txq;
	struct sta_info *sta;
	int ret, tx0, t;

	if (!g_local->ops->ampdu_action ||
	    ieee80211_hw_check(&g_local->hw, TX_AMPDU_SETUP_IN_HW))
		return;
	rcu_read_lock();
	sta = sta_info_get(vif_to_sdata(g_vif), ap->addr);
	rcu_read_unlock();
	if (!sta || !sta->sta.deflink.ht_cap.ht_supported)
		return;
	/* (a request the rate control made with the first data ends
	 * first: the one started here then runs its whole response
	 * interval) */
	{
		u64 t0 = hrtimer_now_ns();

		while ((rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]) ||
			READ_ONCE(sta->ampdu_mlme.tid_start_tx[0])) &&
		       hrtimer_now_ns() - t0 < 2000000000ull)
			cs_run_ms(5);
	}
	ret = ieee80211_start_tx_ba_session(&sta->sta, 0, 0);
	if (ret && ret != -EAGAIN)
		kprintf("  %s: start_tx_ba_session: %d\n", g_d->name, ret);
	T_ASSERT(!ret || ret == -EAGAIN);
	cs_run_ms(10);
	tx0 = ap->data_rx_protected;
	for (int i = 0; i < 3; i++)
		sta_send_ip(120 + i);
	/* (the stack's transmit work runs on host time: the bound is
	 * host time; an unanswered request is still pending when the
	 * frames are out -- they were not held until it ended) */
	{
		u64 t0 = hrtimer_now_ns();

		while (ap->data_rx_protected < tx0 + 3 &&
		       hrtimer_now_ns() - t0 < 2000000000ull)
			cs_run_ms(5);
	}
	if (ap->data_rx_protected < tx0 + 3)
		kprintf("  %s: data held while the ADDBA was pending (%d of 3)\n",
			g_d->name, ap->data_rx_protected - tx0);
	T_ASSERT(ap->data_rx_protected >= tx0 + 3);
	if (g_addba_mode == CS_ADDBA_SILENT && !ret) {
		bool pending = rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]) ||
			       READ_ONCE(sta->ampdu_mlme.tid_start_tx[0]);

		if (!pending)
			kprintf("  %s: the data went out only after the unanswered request ended\n",
				g_d->name);
		T_ASSERT(pending);
	}
	/* the request ends: within the response interval (HZ) plus a
	 * margin -- of host time too: the session's work, its grace
	 * periods and the driver's callback run on host time, the
	 * response timer on the simulated ticks (which run ahead) */
	{
		u64 t0 = hrtimer_now_ns();

		while ((rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]) ||
			READ_ONCE(sta->ampdu_mlme.tid_start_tx[0])) &&
		       hrtimer_now_ns() - t0 < 2000000000ull)
			cs_run_ms(5);
	}
	if (rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]))
		kprintf("  %s: the session of TID 0 is still there (state 0x%lx, start %d, ADDBA requests %d)\n",
			g_d->name,
			((struct tid_ampdu_tx *)rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]))->state,
			ret, g_addba_req_total);
	T_ASSERT(!rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]));
	T_ASSERT(!READ_ONCE(sta->ampdu_mlme.tid_start_tx[0]));
	txq = sta->sta.txq[0];
	if (txq)
		T_ASSERT(!test_bit(IEEE80211_TXQ_STOP, &to_txq_info(txq)->flags));
	T_ASSERT(!g_ba[0].active);
	tx0 = ap->data_rx_protected;
	for (int i = 0; i < 3; i++)
		sta_send_ip(130 + i);
	for (t = 0; t < 200 && ap->data_rx_protected < tx0 + 3; t += 5)
		cs_run_ms(5);
	T_ASSERT(ap->data_rx_protected >= tx0 + 3);
	kprintf("  %s: ADDBA %s: data kept flowing, the session ended\n",
		g_d->name, g_addba_mode == CS_ADDBA_DECLINE ? "declined" :
							      "unanswered");
}

/* Accept mode, for models that complete A-MPDUs: a session on TID 0
 * (minstrel_ht may have started it with the first data already), up to
 * operational with the AP's agreement, then a burst of 64 frames: every
 * one an A-MPDU subframe within the window (retries only add to the
 * count), all of them received, the AP's window moved on. */
static void ba_accept_check(struct cs_ap *ap)
{
	struct tid_ampdu_tx *tid_tx;
	struct sta_info *sta;
	int ret, a0, tx0;
	u16 w0;
	u64 t0;

	if (!g_local->ops->ampdu_action)
		return;
	T_ASSERT(!ieee80211_hw_check(&g_local->hw, TX_AMPDU_SETUP_IN_HW));
	rcu_read_lock();
	sta = sta_info_get(vif_to_sdata(g_vif), ap->addr);
	rcu_read_unlock();
	if (!sta || !sta->sta.deflink.ht_cap.ht_supported)
		return;
	ret = ieee80211_start_tx_ba_session(&sta->sta, 0, 0);
	if (ret && ret != -EAGAIN && ret != -EALREADY)
		kprintf("  %s: start_tx_ba_session: %d\n", g_d->name, ret);
	T_ASSERT(!ret || ret == -EAGAIN || ret == -EALREADY);
	sta_send_ip(140);
	t0 = hrtimer_now_ns();
	for (;;) {
		tid_tx = rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]);
		if ((tid_tx && test_bit(HT_AGG_STATE_OPERATIONAL, &tid_tx->state) &&
		     g_ba[0].active) || hrtimer_now_ns() - t0 >= 2000000000ull)
			break;
		cs_run_ms(5);
	}
	if (!tid_tx || !test_bit(HT_AGG_STATE_OPERATIONAL, &tid_tx->state) ||
	    !g_ba[0].active)
		kprintf("  %s: no operational session on TID 0 (state 0x%lx, agreement %d, ADDBA requests %d)\n",
			g_d->name, tid_tx ? tid_tx->state : 0ul, g_ba[0].active,
			g_addba_req_total);
	T_ASSERT(tid_tx && test_bit(HT_AGG_STATE_OPERATIONAL, &tid_tx->state));
	T_ASSERT(g_ba[0].active);
	a0 = g_ba[0].ampdu_rx;
	w0 = g_ba[0].win_start;
	tx0 = ap->data_rx_protected;
	for (int i = 0; i < 64; i++)
		sta_send_ip(140 + (i & 7));
	t0 = hrtimer_now_ns();
	while (ap->data_rx_protected < tx0 + 64 &&
	       hrtimer_now_ns() - t0 < 2000000000ull)
		cs_run_ms(5);
	cs_run_ms(50);
	if (ap->data_rx_protected < tx0 + 64 || g_ba[0].ampdu_rx < a0 + 64)
		kprintf("  %s: A-MPDU burst: %d of 64 frames received, %d subframes\n",
			g_d->name, ap->data_rx_protected - tx0,
			g_ba[0].ampdu_rx - a0);
	T_ASSERT(ap->data_rx_protected >= tx0 + 64);
	T_ASSERT(g_ba[0].ampdu_rx >= a0 + 64);
	/* (the AP's window start moves only with subframes past its end,
	 * or a BlockAckReq: 64 frames in a window of 64 may leave it) */
	T_EQ(g_ba_err, 0);
	T_EQ(fw_errors(), 0);
	kprintf("  %s: A-MPDU session on TID 0 (window %u, start %u -> %u): %d subframes, %d BARs\n",
		g_d->name, g_ba[0].buf, w0, g_ba[0].win_start, g_ba[0].ampdu_rx - a0,
		g_ba[0].bar_rx);
}

void cs_fw_tx(const unsigned char *frame, int len, bool protected)
{
	struct air_frame *f;

	if (len < 24)
		return;
	f = kmalloc(sizeof(*f) + (size_t)len, GFP_ATOMIC);
	if (!f)
		return;
	f->next = NULL;
	f->flags = 0;
	f->hw_key = protected;
	f->iv_len = protected ? IEEE80211_CCMP_HDR_LEN : 0;
	f->freq = g_local ? radio_freq() : 0;
	f->len = len;
	memcpy(f->data, frame, (size_t)len);
	spin_lock_bh(&g_air_lock);
	*g_air_tail = f;
	g_air_tail = &f->next;
	cs_air_frames++;
	spin_unlock_bh(&g_air_lock);
}

void cs_fw_ampdu_subframe(const unsigned char *hdr, int len)
{
	const struct ieee80211_hdr *h = (const void *)hdr;

	if (len < 26 || !ieee80211_is_data_qos(h->frame_control) || !g_ap ||
	    !ether_addr_equal(h->addr1, g_ap->addr)) {
		ba_err("A-MPDU subframe that is no QoS data to the AP", -1);
		return;
	}
	ap_ba_data(h);
}

void cs_send_ip(int n)
{
	T_ASSERT(g_d && g_ap);
	for (int i = 0; i < n; i++)
		sta_send_ip(100 + (i & 15));
}

static void connection(struct cs_ap *ap)
{
	static const u8 ptk[16] = "0123456789abcdef";
	static const u8 gtk[16] = "fedcba9876543210";
	static const u8 igtk[16] = "ABCDEFGHIJKLMNOP";
	int from, mid, ret, rx0, tx0;

	T_ASSERT(g_d);
	ap->probes = ap->auths = ap->assocs = ap->deauths = 0;
	ap->data_rx = ap->data_rx_protected = ap->eapol_rx = ap->null_rx = 0;
	ap_keys_clear();
	g_ap_crypt_errors = g_ap_sw_rx = g_ap_sw_tx = 0;
	memset(g_ba, 0, sizeof(g_ba));
	from = cs_mark();
	ret = cs_scan();
	if (ret)
		kprintf("  %s: scan: %d\n", g_d->name, ret);
	T_EQ(ret, 0);
	if (!ap->probes) {
		kprintf("  %s: the scan never probed %s:\n", g_d->name, ap->ssid);
		cs_dump(from);
	}
	T_ASSERT(ap->probes >= 1);
	T_EQ(fw_errors(), 0);
	g_ap = ap;
	g_last_beacon_tick = timer_ticks();
	g_auth_mark = cs_mark();
	do_connect(ap);
	eapol_exchange(ap);
	new_key(ap->addr, 0, ptk);
	new_key(NULL, 1, gtk);
	if (g_sae)
		new_key_cipher(NULL, 4, igtk, WLAN_CIPHER_SUITE_AES_CMAC);
	authorize(ap->addr);
	cs_run_ms(50);
	T_EQ(fw_errors(), 0);
	/* data both ways through the keys */
	tx0 = ap->data_rx_protected;
	for (int i = 0; i < 3; i++)
		sta_send_ip(100 + i);
	for (int t = 0; t < 1000 && ap->data_rx_protected == tx0; t += 5)
		cs_run_ms(5);
	if (ap->data_rx_protected == tx0)
		kprintf("  %s: no protected data on the air (%d data frames)\n",
			g_d->name, ap->data_rx);
	T_ASSERT(ap->data_rx_protected > tx0);
	rx0 = g_d->netif_count ? g_d->netif_count() : 0;
	ap_send_data(ap, false);
	/* (the receive path may run deferred: up to a second) */
	for (int t = 0; t < 1000 && g_d->netif_count &&
			g_d->netif_count() == rx0; t += 5)
		cs_run_ms(5);
	if (g_d->netif_count && g_d->netif_count() == rx0)
		kprintf("  %s: the AP's protected data never reached the interface\n",
			g_d->name);
	if (g_d->netif_count)
		T_ASSERT(g_d->netif_count() > rx0);
	cs_run_ms(200);
	T_EQ(fw_errors(), 0);
	if (g_addba_mode != CS_ADDBA_ACCEPT)
		ba_no_agreement_check(ap);
	else if (g_d->ampdu)
		ba_accept_check(ap);
	/* (a beacon after the association gives the link its beacon rate
	 * when the scan heard only probe responses) */
	for (int t = 0; t < 1000 && g_vif && !g_vif->bss_conf.beacon_rate; t += 5)
		cs_run_ms(5);
	kprintf("  %s: connected to %s (%u MHz)\n", g_d->name, ap->ssid,
		ap->freq);
	if (g_d->connected)
		g_d->connected(g_d->ctx);
	check_connect(from);
	mid = cs_mark();
	deauth(ap->addr);
	cs_run_ms(100);
	T_EQ(fw_errors(), 0);
	check_disconnect(mid);
	T_ASSERT(ap->deauths >= 1);
	T_ASSERT(!netif_carrier_ok(g_d->ndev));
	/* the frames the stack encrypted or decrypted itself: real CCMP,
	 * every one verified */
	if (g_ap_sw_rx || g_ap_sw_tx || g_ap_crypt_errors)
		kprintf("  %s: software CCMP: %d frames from the station verified, %d sent to it, %d failures\n",
			g_d->name, g_ap_sw_rx, g_ap_sw_tx, g_ap_crypt_errors);
	T_EQ(g_ap_crypt_errors, 0);
	if (g_ba_err)
		kprintf("  %s: %d block ack violations\n", g_d->name, g_ba_err);
	T_EQ(g_ba_err, 0);
	g_ap = NULL;
	kprintf("  %s: disconnected from %s\n", g_d->name, ap->ssid);
}

void cs_connection(struct cs_ap *ap)
{
	g_sae = false;
	connection(ap);
}

void cs_connection_sae(struct cs_ap *ap)
{
	T_ASSERT(g_d && cs_can_sae());
	g_sae = true;
	connection(ap);
	g_sae = false;
	kprintf("  %s: WPA3-Personal (SAE, MFP) connection to %s done\n",
		g_d->name, ap->ssid);
}

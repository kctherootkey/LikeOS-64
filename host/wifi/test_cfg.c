/* Host tests of the wireless core (host/test-wifi.sh cfg): cfg80211,
 * nl80211, regulatory, the BSS table, the SME and rfkill, over the real
 * generic netlink and attribute code with the transport, net device
 * registry and devfs faked (hnet.c), with fake SoftMAC and full-MAC
 * drivers.  Groups: cfg80211, nl80211, reg, rfkill (all by default; a
 * group name as argument runs one).
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "cfgtest"
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/reg.h"
#include "kernel/net/wireless/nl80211_int.h"
#include "kernel/net/wireless/rfkill_int.h"
#include "kernel/net/wireless/wl_sysfs.h"
#include "hnet.h"

void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
void cfg80211_reg_run_pending(void);
bool cfg80211_reg_check_pending(void);
void cfg80211_reg_check_expire(void);
static int g_argc;
static char **g_argv;

static u32 g_seed = 12345;
static u32 trand(void)
{
	g_seed = g_seed * 1103515245u + 12345u;
	return g_seed >> 8;
}

/* ===========================================================================
 * Fake drivers
 * ======================================================================== */

#define CHAN2G(n) { .band = NL80211_BAND_2GHZ, .center_freq = 2407 + 5 * (n), \
		    .hw_value = (n), .max_power = 20 }
#define CHAN5G(n) { .band = NL80211_BAND_5GHZ, .center_freq = 5000 + 5 * (n), \
		    .hw_value = (n), .max_power = 20 }
#define CHAN6G(n) { .band = NL80211_BAND_6GHZ, .center_freq = 5950 + 5 * (n), \
		    .hw_value = (n), .max_power = 20 }

struct fake_drv {
	struct wiphy *wiphy;
	struct net_device *ndev;
	struct wireless_dev wdev;
	struct ieee80211_channel ch2[14];
	struct ieee80211_channel ch5[25];
	struct ieee80211_channel ch6[59];
	struct ieee80211_supported_band b2, b5, b6;
	struct ieee80211_sband_iftype_data iftd6;
	bool fullmac;
	int scans, auths, assocs, deauths, disassocs, keys, delkeys, defkeys;
	int connects, disconnects, aps, stas, mgmt_tx, ctrl_tx, ps_calls;
	int cqm_calls, pmksa, changed_station, regs_updates, testmode;
	u32 last_stypes;
	u8 key[32];
	int key_len;
	struct cfg80211_scan_request *scan_req;
	int scan_err;
	struct cfg80211_bss *auth_bss, *assoc_bss;
	u8 bssid[ETH_ALEN];
	struct wiphy_work resp_work;
	int pending; /* 1 auth response, 2 assoc response */
	bool authorized;
};

static struct ieee80211_rate fake_rates[] = {
	{ .bitrate = 10 }, { .bitrate = 20, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60 }, { .bitrate = 90 }, { .bitrate = 120 }, { .bitrate = 180 },
	{ .bitrate = 240 }, { .bitrate = 360 }, { .bitrate = 480 }, { .bitrate = 540 },
};

static const u32 fake_ciphers[] = {
	WLAN_CIPHER_SUITE_WEP40, WLAN_CIPHER_SUITE_WEP104, WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP, WLAN_CIPHER_SUITE_CCMP_256, WLAN_CIPHER_SUITE_GCMP,
	WLAN_CIPHER_SUITE_GCMP_256, WLAN_CIPHER_SUITE_AES_CMAC,
	WLAN_CIPHER_SUITE_BIP_CMAC_256, WLAN_CIPHER_SUITE_BIP_GMAC_128,
	WLAN_CIPHER_SUITE_BIP_GMAC_256,
};

static const struct ieee80211_txrx_stypes fake_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_STATION] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4),
	},
	[NL80211_IFTYPE_AP] = {
		.tx = 0xffff,
		.rx = BIT(IEEE80211_STYPE_ASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_REASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
		      BIT(IEEE80211_STYPE_DISASSOC >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_DEAUTH >> 4) |
		      BIT(IEEE80211_STYPE_ACTION >> 4),
	},
};

static const struct ieee80211_iface_limit fake_limits[] = {
	{ .max = 1, .types = BIT(NL80211_IFTYPE_STATION) },
	{ .max = 1, .types = BIT(NL80211_IFTYPE_AP) },
};
static const struct ieee80211_iface_combination fake_combs[] = {
	{ .limits = fake_limits, .n_limits = 2, .max_interfaces = 2,
	  .num_different_channels = 1, .beacon_int_infra_match = true },
};

static const u8 fake_ext_capa[] = { 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x40 };

static struct fake_drv *drv_of(struct wiphy *wiphy)
{
	return *(struct fake_drv **)wiphy_priv(wiphy);
}

static void build_auth_resp(struct fake_drv *d, u8 *buf, size_t *len, u16 status)
{
	struct ieee80211_mgmt *m = (void *)buf;

	memset(buf, 0, 64);
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH);
	memcpy(m->da, d->ndev->dev_addr, ETH_ALEN);
	memcpy(m->sa, d->bssid, ETH_ALEN);
	memcpy(m->bssid, d->bssid, ETH_ALEN);
	m->u.auth.auth_alg = cpu_to_le16(WLAN_AUTH_OPEN);
	m->u.auth.auth_transaction = cpu_to_le16(2);
	m->u.auth.status_code = cpu_to_le16(status);
	*len = offsetof(struct ieee80211_mgmt, u.auth.variable);
}

static void fake_resp_work(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct fake_drv *d = container_of(work, struct fake_drv, resp_work);
	u8 buf[128];
	size_t len;

	(void)wiphy;
	if (d->pending == 1) {
		build_auth_resp(d, buf, &len, WLAN_STATUS_SUCCESS);
		d->pending = 0;
		cfg80211_rx_mlme_mgmt(d->ndev, buf, len);
	} else if (d->pending == 2) {
		struct ieee80211_mgmt *m = (void *)buf;
		struct cfg80211_rx_assoc_resp_data data = { .uapsd_queues = -1 };

		memset(buf, 0, sizeof(buf));
		m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					       IEEE80211_STYPE_ASSOC_RESP);
		memcpy(m->da, d->ndev->dev_addr, ETH_ALEN);
		memcpy(m->sa, d->bssid, ETH_ALEN);
		memcpy(m->bssid, d->bssid, ETH_ALEN);
		m->u.assoc_resp.status_code = 0;
		m->u.assoc_resp.aid = cpu_to_le16(1);
		data.buf = buf;
		data.len = offsetof(struct ieee80211_mgmt, u.assoc_resp.variable);
		data.links[0].bss = d->assoc_bss;
		data.links[0].status = WLAN_STATUS_SUCCESS;
		d->pending = 0;
		d->assoc_bss = NULL;
		cfg80211_rx_assoc_resp(d->ndev, &data);
	}
}

static int fake_scan(struct wiphy *wiphy, struct cfg80211_scan_request *req)
{
	struct fake_drv *d = drv_of(wiphy);

	d->scans++;
	if (d->scan_err)
		return d->scan_err;
	T_ASSERT(!d->scan_req);
	T_ASSERT(req->n_channels);
	T_ASSERT(req->n_ssids || !req->ssids);
	/* a split-scan firmware: 6 GHz channels in a scan of their own,
	 * and room for 67 of them */
	if (wiphy->flags & WIPHY_FLAG_SPLIT_SCAN_6GHZ) {
		T_ASSERT(req->n_channels <= 67);
		for (u32 i = 0; i < req->n_channels; i++)
			T_EQ(req->channels[i]->band == NL80211_BAND_6GHZ,
			     req->scan_6ghz);
		T_ASSERT(req->scan_6ghz || !req->n_6ghz_params);
		for (u32 i = 0; i < req->n_6ghz_params; i++) {
			T_ASSERT(req->scan_6ghz_params[i].channel_idx <
				 req->n_channels);
			T_ASSERT(is_valid_ether_addr(req->scan_6ghz_params[i].bssid));
		}
	}
	d->scan_req = req;
	return 0;
}

static void fake_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct fake_drv *d = drv_of(wiphy);
	struct cfg80211_scan_info info = { .aborted = true };

	(void)wdev;
	if (d->scan_req) {
		cfg80211_scan_done(d->scan_req, &info);
		d->scan_req = NULL;
	}
}

static int fake_auth(struct wiphy *wiphy, struct net_device *dev,
		     struct cfg80211_auth_request *req)
{
	struct fake_drv *d = drv_of(wiphy);

	(void)dev;
	d->auths++;
	memcpy(d->bssid, req->bss->bssid, ETH_ALEN);
	d->pending = 1;
	wiphy_work_queue(wiphy, &d->resp_work);
	return 0;
}

static int fake_assoc(struct wiphy *wiphy, struct net_device *dev,
		      struct cfg80211_assoc_request *req)
{
	struct fake_drv *d = drv_of(wiphy);

	(void)dev;
	d->assocs++;
	memcpy(d->bssid, req->bss->bssid, ETH_ALEN);
	d->assoc_bss = req->bss;
	d->pending = 2;
	wiphy_work_queue(wiphy, &d->resp_work);
	return 0;
}

static void fake_tx_mlme(struct fake_drv *d, u16 stype, const u8 *bssid,
			 u16 reason)
{
	u8 buf[64];
	struct ieee80211_mgmt *m = (void *)buf;

	memset(buf, 0, sizeof(buf));
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | stype);
	memcpy(m->da, bssid, ETH_ALEN);
	memcpy(m->sa, d->ndev->dev_addr, ETH_ALEN);
	memcpy(m->bssid, bssid, ETH_ALEN);
	m->u.deauth.reason_code = cpu_to_le16(reason);
	cfg80211_tx_mlme_mgmt(d->ndev, buf,
			      offsetofend(struct ieee80211_mgmt, u.deauth.reason_code),
			      false);
}

static int fake_deauth(struct wiphy *wiphy, struct net_device *dev,
		       struct cfg80211_deauth_request *req)
{
	struct fake_drv *d = drv_of(wiphy);

	(void)dev;
	d->deauths++;
	if (d->wdev.connected &&
	    ether_addr_equal(d->wdev.u.client.connected_addr, req->bssid))
		fake_tx_mlme(d, IEEE80211_STYPE_DEAUTH, req->bssid,
			     req->reason_code);
	return 0;
}

static int fake_disassoc(struct wiphy *wiphy, struct net_device *dev,
			 struct cfg80211_disassoc_request *req)
{
	struct fake_drv *d = drv_of(wiphy);

	(void)dev;
	d->disassocs++;
	fake_tx_mlme(d, IEEE80211_STYPE_DISASSOC, req->ap_addr, req->reason_code);
	return 0;
}

static int fake_connect(struct wiphy *wiphy, struct net_device *dev,
			struct cfg80211_connect_params *sme)
{
	struct fake_drv *d = drv_of(wiphy);
	struct cfg80211_connect_resp_params cr = {};
	static const u8 fm_bssid[ETH_ALEN] = { 0x02, 0xfb, 0, 0, 0, 1 };

	d->connects++;
	cr.status = WLAN_STATUS_SUCCESS;
	cr.links[0].bssid = sme->bssid ? sme->bssid : fm_bssid;
	cr.timeout_reason = NL80211_TIMEOUT_UNSPECIFIED;
	cfg80211_connect_done(dev, &cr, GFP_KERNEL);
	return 0;
}

static int fake_disconnect(struct wiphy *wiphy, struct net_device *dev,
			   u16 reason)
{
	struct fake_drv *d = drv_of(wiphy);

	d->disconnects++;
	cfg80211_disconnected(dev, reason, NULL, 0, true, GFP_KERNEL);
	return 0;
}

static int fake_add_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			int link_id, u8 key_index, bool pairwise,
			const u8 *mac_addr, struct key_params *params)
{
	struct fake_drv *d = drv_of(wiphy);

	(void)wdev;
	(void)link_id;
	(void)key_index;
	(void)pairwise;
	(void)mac_addr;
	d->keys++;
	d->key_len = params->key_len;
	if (params->key_len > 0 && params->key_len <= 32)
		memcpy(d->key, params->key, (size_t)params->key_len);
	return 0;
}

static int fake_get_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			int link_id, u8 key_index, bool pairwise,
			const u8 *mac_addr, void *cookie,
			void (*callback)(void *cookie, struct key_params *))
{
	static const u8 seq[6] = { 1, 2, 3, 4, 5, 6 };
	struct key_params p = { .seq = seq, .seq_len = 6,
				.cipher = WLAN_CIPHER_SUITE_CCMP };

	(void)wiphy;
	(void)wdev;
	(void)link_id;
	(void)key_index;
	(void)pairwise;
	(void)mac_addr;
	callback(cookie, &p);
	return 0;
}

static int fake_del_key(struct wiphy *wiphy, struct wireless_dev *wdev,
			int link_id, u8 key_index, bool pairwise,
			const u8 *mac_addr)
{
	(void)wdev;
	(void)link_id;
	(void)key_index;
	(void)pairwise;
	(void)mac_addr;
	drv_of(wiphy)->delkeys++;
	return 0;
}

static int fake_set_default_key(struct wiphy *wiphy, struct net_device *netdev,
				int link_id, u8 key_index, bool unicast,
				bool multicast)
{
	(void)netdev;
	(void)link_id;
	(void)key_index;
	(void)unicast;
	(void)multicast;
	drv_of(wiphy)->defkeys++;
	return 0;
}

static int fake_set_default_mgmt_key(struct wiphy *wiphy,
				     struct wireless_dev *wdev, int link_id,
				     u8 key_index)
{
	(void)wdev;
	(void)link_id;
	(void)key_index;
	drv_of(wiphy)->defkeys++;
	return 0;
}

static int fake_get_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			    const u8 *mac, struct station_info *sinfo)
{
	(void)wiphy;
	(void)wdev;
	(void)mac;
	sinfo->filled = BIT_ULL(NL80211_STA_INFO_SIGNAL) |
			BIT_ULL(NL80211_STA_INFO_TX_BITRATE) |
			BIT_ULL(NL80211_STA_INFO_RX_BITRATE) |
			BIT_ULL(NL80211_STA_INFO_RX_BYTES64) |
			BIT_ULL(NL80211_STA_INFO_TX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_CHAIN_SIGNAL);
	sinfo->signal = -52;
	sinfo->chains = 3;
	sinfo->chain_signal[0] = -53;
	sinfo->chain_signal[1] = -55;
	sinfo->txrate.flags = RATE_INFO_FLAGS_VHT_MCS | RATE_INFO_FLAGS_SHORT_GI;
	sinfo->txrate.mcs = 9;
	sinfo->txrate.nss = 2;
	sinfo->txrate.bw = RATE_INFO_BW_80;
	sinfo->rxrate.flags = RATE_INFO_FLAGS_HE_MCS;
	sinfo->rxrate.mcs = 11;
	sinfo->rxrate.nss = 2;
	sinfo->rxrate.bw = RATE_INFO_BW_80;
	sinfo->rx_bytes = 1234567;
	sinfo->tx_packets = 99;
	return 0;
}

static int fake_dump_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			     int idx, u8 *mac, struct station_info *sinfo)
{
	struct fake_drv *d = drv_of(wiphy);

	if (idx > 0 || !d->wdev.connected)
		return -ENOENT;
	memcpy(mac, d->wdev.u.client.connected_addr, ETH_ALEN);
	return fake_get_station(wiphy, wdev, mac, sinfo);
}

static int fake_change_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			       const u8 *mac, struct station_parameters *params)
{
	struct fake_drv *d = drv_of(wiphy);
	int err;

	(void)mac;
	err = cfg80211_check_station_change(wiphy, params,
					    wdev->iftype == NL80211_IFTYPE_AP ?
						    CFG80211_STA_AP_CLIENT :
						    CFG80211_STA_AP_STA);
	if (err)
		return err;
	d->changed_station++;
	if (params->sta_flags_mask & BIT(NL80211_STA_FLAG_AUTHORIZED))
		d->authorized = params->sta_flags_set & BIT(NL80211_STA_FLAG_AUTHORIZED);
	return 0;
}

static int fake_add_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			    const u8 *mac, struct station_parameters *params)
{
	(void)wdev;
	(void)mac;
	(void)params;
	drv_of(wiphy)->stas++;
	return 0;
}

static int fake_del_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			    struct station_del_parameters *params)
{
	(void)wdev;
	(void)params;
	drv_of(wiphy)->stas--;
	return 0;
}

static int fake_change_iface(struct wiphy *wiphy, struct net_device *dev,
			     enum nl80211_iftype type, struct vif_params *params)
{
	(void)wiphy;
	(void)params;
	dev->ieee80211_ptr->iftype = type;
	return 0;
}

static int fake_start_ap(struct wiphy *wiphy, struct net_device *dev,
			 struct cfg80211_ap_settings *settings)
{
	(void)dev;
	(void)settings;
	drv_of(wiphy)->aps++;
	return 0;
}

static int fake_change_beacon(struct wiphy *wiphy, struct net_device *dev,
			      struct cfg80211_ap_update *info)
{
	(void)wiphy;
	(void)dev;
	(void)info;
	return 0;
}

static int fake_stop_ap(struct wiphy *wiphy, struct net_device *dev,
			unsigned int link_id)
{
	(void)dev;
	(void)link_id;
	drv_of(wiphy)->aps--;
	return 0;
}

static int fake_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
			struct cfg80211_mgmt_tx_params *params, u64 cookie)
{
	struct cfg80211_tx_status st = { .cookie = cookie, .buf = params->buf,
					 .len = params->len, .ack = true };

	drv_of(wiphy)->mgmt_tx++;
	cfg80211_mgmt_tx_status_ext(wdev, &st, GFP_KERNEL);
	return 0;
}

static void fake_update_regs(struct wiphy *wiphy, struct wireless_dev *wdev,
			     struct mgmt_frame_regs *upd)
{
	(void)wdev;
	drv_of(wiphy)->regs_updates++;
	drv_of(wiphy)->last_stypes = upd->interface_stypes;
}

static int fake_set_power_mgmt(struct wiphy *wiphy, struct net_device *dev,
			       bool enabled, int timeout)
{
	(void)dev;
	(void)enabled;
	(void)timeout;
	drv_of(wiphy)->ps_calls++;
	return 0;
}

static int fake_set_cqm(struct wiphy *wiphy, struct net_device *dev,
			s32 rssi_thold, u32 rssi_hyst)
{
	(void)dev;
	(void)rssi_thold;
	(void)rssi_hyst;
	drv_of(wiphy)->cqm_calls++;
	return 0;
}

static int fake_tx_control_port(struct wiphy *wiphy, struct net_device *dev,
				const u8 *buf, size_t len, const u8 *dest,
				const __be16 proto, const bool noencrypt,
				int link_id, u64 cookie)
{
	(void)dev;
	(void)buf;
	(void)len;
	(void)dest;
	(void)proto;
	(void)noencrypt;
	(void)link_id;
	(void)cookie;
	drv_of(wiphy)->ctrl_tx++;
	return 0;
}

static int fake_pmksa(struct wiphy *wiphy, struct net_device *dev,
		      struct cfg80211_pmksa *pmksa)
{
	(void)dev;
	(void)pmksa;
	drv_of(wiphy)->pmksa++;
	return 0;
}

static int fake_flush_pmksa(struct wiphy *wiphy, struct net_device *dev)
{
	(void)dev;
	drv_of(wiphy)->pmksa = 0;
	return 0;
}

static int fake_set_wiphy_params(struct wiphy *wiphy, int radio_idx, u32 changed)
{
	(void)wiphy;
	(void)radio_idx;
	(void)changed;
	return 0;
}

static int fake_testmode(struct wiphy *wiphy, struct wireless_dev *wdev,
			 void *data, int len)
{
	struct sk_buff *skb;

	(void)wdev;
	drv_of(wiphy)->testmode++;
	skb = cfg80211_testmode_alloc_reply_skb(wiphy, len + 16);
	if (!skb)
		return -ENOMEM;
	if (nla_put(skb, 1, len, data)) {
		kfree_skb(skb);
		return -ENOBUFS;
	}
	return cfg80211_testmode_reply(skb);
}

static int fake_roc(struct wiphy *wiphy, struct wireless_dev *wdev,
		    struct ieee80211_channel *chan, unsigned int duration,
		    u64 cookie, const u8 *rx_addr)
{
	(void)wiphy;
	(void)rx_addr;
	cfg80211_ready_on_channel(wdev, cookie, chan, duration, GFP_KERNEL);
	return 0;
}

static int fake_cancel_roc(struct wiphy *wiphy, struct wireless_dev *wdev,
			   u64 cookie)
{
	(void)wiphy;
	(void)wdev;
	(void)cookie;
	return 0;
}

/* The channel definition a driver reports for a connection (get_channel):
 * set by a test, otherwise none. */
static struct cfg80211_chan_def g_getchan;

static int fake_get_channel(struct wiphy *wiphy, struct wireless_dev *wdev,
			    unsigned int link_id,
			    struct cfg80211_chan_def *chandef)
{
	(void)wiphy;
	(void)wdev;
	(void)link_id;
	if (!g_getchan.chan)
		return -ENODATA;
	*chandef = g_getchan;
	return 0;
}

static const struct cfg80211_ops fake_softmac_ops = {
	.get_channel = fake_get_channel,
	.scan = fake_scan,
	.abort_scan = fake_abort_scan,
	.auth = fake_auth,
	.assoc = fake_assoc,
	.deauth = fake_deauth,
	.disassoc = fake_disassoc,
	.add_key = fake_add_key,
	.get_key = fake_get_key,
	.del_key = fake_del_key,
	.set_default_key = fake_set_default_key,
	.set_default_mgmt_key = fake_set_default_mgmt_key,
	.get_station = fake_get_station,
	.dump_station = fake_dump_station,
	.change_station = fake_change_station,
	.add_station = fake_add_station,
	.del_station = fake_del_station,
	.change_virtual_intf = fake_change_iface,
	.start_ap = fake_start_ap,
	.change_beacon = fake_change_beacon,
	.stop_ap = fake_stop_ap,
	.mgmt_tx = fake_mgmt_tx,
	.update_mgmt_frame_registrations = fake_update_regs,
	.set_power_mgmt = fake_set_power_mgmt,
	.set_cqm_rssi_config = fake_set_cqm,
	.tx_control_port = fake_tx_control_port,
	.set_pmksa = fake_pmksa,
	.del_pmksa = fake_pmksa,
	.flush_pmksa = fake_flush_pmksa,
	.set_wiphy_params = fake_set_wiphy_params,
	.testmode_cmd = fake_testmode,
	.remain_on_channel = fake_roc,
	.cancel_remain_on_channel = fake_cancel_roc,
};

static const struct cfg80211_ops fake_fullmac_ops = {
	.scan = fake_scan,
	.connect = fake_connect,
	.disconnect = fake_disconnect,
	.add_key = fake_add_key,
	.del_key = fake_del_key,
	.set_default_key = fake_set_default_key,
	.get_station = fake_get_station,
	.change_virtual_intf = fake_change_iface,
	.set_power_mgmt = fake_set_power_mgmt,
};

static void fake_setup_bands(struct fake_drv *d)
{
	static const int c5[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108,
				  112, 116, 120, 124, 128, 132, 136, 140, 144,
				  149, 153, 157, 161, 165 };

	for (int i = 0; i < 13; i++)
		d->ch2[i] = (struct ieee80211_channel)CHAN2G(i + 1);
	d->ch2[13] = (struct ieee80211_channel){ .band = NL80211_BAND_2GHZ,
						 .center_freq = 2484,
						 .hw_value = 14,
						 .max_power = 20 };
	for (int i = 0; i < 25; i++)
		d->ch5[i] = (struct ieee80211_channel)CHAN5G(c5[i]);
	for (int i = 0; i < 59; i++)
		d->ch6[i] = (struct ieee80211_channel)CHAN6G(1 + 4 * i);
	d->b2.channels = d->ch2;
	d->b2.n_channels = 14;
	d->b2.bitrates = fake_rates;
	d->b2.n_bitrates = 12;
	d->b2.ht_cap.ht_supported = true;
	d->b2.ht_cap.cap = IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
			   IEEE80211_HT_CAP_SGI_20 | IEEE80211_HT_CAP_SGI_40;
	d->b2.ht_cap.mcs.rx_mask[0] = 0xff;
	d->b2.ht_cap.mcs.rx_mask[1] = 0xff;
	d->b5 = d->b2;
	d->b5.channels = d->ch5;
	d->b5.n_channels = 25;
	d->b5.bitrates = fake_rates + 4;
	d->b5.n_bitrates = 8;
	d->b5.vht_cap.vht_supported = true;
	d->b5.vht_cap.cap = IEEE80211_VHT_CAP_SHORT_GI_80;
	d->b5.vht_cap.vht_mcs.rx_mcs_map = cpu_to_le16(0xfffa);
	d->b6.channels = d->ch6;
	d->b6.n_channels = 59;
	d->b6.bitrates = fake_rates + 4;
	d->b6.n_bitrates = 8;
	d->iftd6.types_mask = BIT(NL80211_IFTYPE_STATION) | BIT(NL80211_IFTYPE_AP);
	d->iftd6.he_cap.has_he = true;
	d->iftd6.he_cap.he_cap_elem.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G;
	d->b6.iftype_data = &d->iftd6;
	d->b6.n_iftype_data = 1;
}

static int fake_ndo_open(net_device_t *dev)
{
	(void)dev;
	return 0;
}

/* called just before wiphy_register (a driver's work before registration) */
static void (*g_pre_register)(struct wiphy *wiphy);

static struct fake_drv *fake_create(bool fullmac, u32 reg_flags, u8 mac_last)
{
	struct fake_drv *d = kzalloc(sizeof(*d), GFP_KERNEL);
	struct wiphy *wiphy;
	net_device_t *ndev;
	int err;

	T_ASSERT(d);
	d->fullmac = fullmac;
	wiphy = wiphy_new(fullmac ? &fake_fullmac_ops : &fake_softmac_ops,
			  sizeof(struct fake_drv *));
	T_ASSERT(wiphy);
	*(struct fake_drv **)wiphy_priv(wiphy) = d;
	d->wiphy = wiphy;
	fake_setup_bands(d);
	wiphy->bands[NL80211_BAND_2GHZ] = &d->b2;
	wiphy->bands[NL80211_BAND_5GHZ] = &d->b5;
	wiphy->bands[NL80211_BAND_6GHZ] = &d->b6;
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) |
				 BIT(NL80211_IFTYPE_AP);
	wiphy->cipher_suites = fake_ciphers;
	wiphy->n_cipher_suites = ARRAY_SIZE(fake_ciphers);
	wiphy->max_scan_ssids = 4;
	wiphy->max_scan_ie_len = 512;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy->mgmt_stypes = fake_stypes;
	wiphy->iface_combinations = fake_combs;
	wiphy->n_iface_combinations = 1;
	wiphy->features = NL80211_FEATURE_SAE | NL80211_FEATURE_INACTIVITY_TIMER;
	wiphy->flags = WIPHY_FLAG_HAS_REMAIN_ON_CHANNEL | WIPHY_FLAG_AP_UAPSD;
	wiphy->max_remain_on_channel_duration = 5000;
	wiphy->extended_capabilities = fake_ext_capa;
	wiphy->extended_capabilities_mask = fake_ext_capa;
	wiphy->extended_capabilities_len = sizeof(fake_ext_capa);
	wiphy->regulatory_flags = reg_flags;
	wiphy->available_antennas_tx = 3;
	wiphy->available_antennas_rx = 3;
	wiphy->perm_addr[0] = 0x02;
	wiphy->perm_addr[5] = mac_last;
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_CONTROL_PORT_OVER_NL80211);
	wiphy_ext_feature_set(wiphy, NL80211_EXT_FEATURE_BEACON_PROTECTION_CLIENT);
	wiphy_work_init(&d->resp_work, fake_resp_work);
	if (g_pre_register)
		g_pre_register(wiphy);
	err = wiphy_register(wiphy);
	T_EQ(err, 0);

	ndev = alloc_netdev(0, "wlan%d", NET_NAME_ENUM, NULL);
	T_ASSERT(ndev);
	ndev->open = fake_ndo_open;
	ndev->dev_addr[0] = 0x02;
	ndev->dev_addr[5] = mac_last;
	d->wdev.wiphy = wiphy;
	d->wdev.iftype = NL80211_IFTYPE_STATION;
	ndev->ieee80211_ptr = &d->wdev;
	d->ndev = ndev;
	rtnl_lock();
	wiphy_lock(wiphy);
	err = cfg80211_register_netdevice(ndev);
	wiphy_unlock(wiphy);
	rtnl_unlock();
	T_EQ(err, 0);
	return d;
}

static void fake_up(struct fake_drv *d)
{
	rtnl_lock();
	T_EQ(dev_change_flags(d->ndev, IFF_UP), 0);
	rtnl_unlock();
}

static void fake_destroy(struct fake_drv *d)
{
	rtnl_lock();
	(void)dev_change_flags(d->ndev, 0);
	wiphy_lock(d->wiphy);
	cfg80211_unregister_wdev(&d->wdev);
	wiphy_unlock(d->wiphy);
	rtnl_unlock();
	free_netdev(d->ndev);
	wiphy_unregister(d->wiphy);
	wiphy_free(d->wiphy);
	kfree(d);
}

/* ---- beacons and probe responses ---- */

static size_t mk_frame(u8 *buf, bool beacon, const u8 *bssid, const u8 *ssid,
		       int ssid_len, int chan, const u8 *extra, size_t extra_len)
{
	struct ieee80211_mgmt *m = (void *)buf;
	u8 *p;

	memset(buf, 0, 64);
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
				       (beacon ? IEEE80211_STYPE_BEACON :
						 IEEE80211_STYPE_PROBE_RESP));
	eth_broadcast_addr(m->da);
	memcpy(m->sa, bssid, ETH_ALEN);
	memcpy(m->bssid, bssid, ETH_ALEN);
	m->u.beacon.beacon_int = cpu_to_le16(100);
	m->u.beacon.capab_info = cpu_to_le16(WLAN_CAPABILITY_ESS |
					     WLAN_CAPABILITY_PRIVACY);
	m->u.beacon.timestamp = cpu_to_le64(0x1122334455ULL);
	p = m->u.beacon.variable;
	*p++ = WLAN_EID_SSID;
	*p++ = (u8)ssid_len;
	if (ssid_len) {
		if (ssid)
			memcpy(p, ssid, (size_t)ssid_len);
		else
			memset(p, 0, (size_t)ssid_len);
	}
	p += ssid_len;
	*p++ = WLAN_EID_SUPP_RATES;
	*p++ = 4;
	*p++ = 0x82;
	*p++ = 0x84;
	*p++ = 0x8b;
	*p++ = 0x96;
	if (chan > 0 && chan <= 14) {
		*p++ = WLAN_EID_DS_PARAMS;
		*p++ = 1;
		*p++ = (u8)chan;
	}
	if (extra && extra_len) {
		memcpy(p, extra, extra_len);
		p += extra_len;
	}
	return (size_t)(p - buf);
}

/* Flush everything: entries seen in this very tick stay (as on a flush
 * right after a scan), so let one pass; a hidden beacon entry goes once
 * its linked probe responses went, so twice. */
static void bss_flush(struct fake_drv *d)
{
	msleep(2);
	cfg80211_bss_flush(d->wiphy);
	cfg80211_bss_flush(d->wiphy);
}

static struct cfg80211_bss *inform(struct fake_drv *d, bool beacon,
				   const u8 *bssid, const char *ssid, int chan,
				   const u8 *extra, size_t extra_len, s32 signal)
{
	u8 buf[1024];
	struct cfg80211_inform_bss data = {
		.chan = ieee80211_get_channel(d->wiphy,
					      chan <= 14 ? 2407 + 5 * chan :
							   5000 + 5 * chan),
		.signal = signal,
	};
	size_t len = mk_frame(buf, beacon, bssid, (const u8 *)ssid,
			      ssid ? (int)strlen(ssid) : 0, chan, extra,
			      extra_len);

	T_ASSERT(data.chan);
	return cfg80211_inform_bss_frame_data(d->wiphy, &data, (void *)buf, len,
					      GFP_KERNEL);
}

/* ===========================================================================
 * The nl80211 client
 * ======================================================================== */

struct nlb {
	u8 buf[8192];
	u32 len;
	struct nlmsghdr *cur;
};

static u32 g_seq = 1;
static u16 g_nl80211_id;
static u32 g_grp_config, g_grp_scan, g_grp_mlme, g_grp_reg;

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

/* the received data of one socket: one buffer per hn_recv */
static u8 g_rx[65536 + 64];

/* Run a request; return the error of its acknowledgement (0, -errno), the
 * replies before it handed to `fn' (when set). */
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

static const struct nlattr *gattr(const struct nlmsghdr *nlh, int type)
{
	return nlmsg_find_attr(nlh, GENL_HDRLEN, type);
}

static u8 gcmd(const struct nlmsghdr *nlh)
{
	return ((const struct genlmsghdr *)nlmsg_data(nlh))->cmd;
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
		if (!strcmp(nla_data(name), "config"))
			g_grp_config = nla_get_u32(gid);
		else if (!strcmp(nla_data(name), "scan"))
			g_grp_scan = nla_get_u32(gid);
		else if (!strcmp(nla_data(name), "mlme"))
			g_grp_mlme = nla_get_u32(gid);
		else if (!strcmp(nla_data(name), "regulatory"))
			g_grp_reg = nla_get_u32(gid);
	}
}

static void resolve_family(u32 port)
{
	struct nlb b;

	nlb_start(&b, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
	nlb_put(&b, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	T_EQ(nl_req(port, &b, resolve_cb, NULL), 0);
	T_ASSERT(g_nl80211_id >= GENL_MIN_ID);
	T_ASSERT(g_grp_config && g_grp_scan && g_grp_mlme && g_grp_reg);
}

/* Wait (up to ms) for an event of `cmd' on `port'; copy it to out. */
static int nl_wait_cmd(u32 port, u8 cmd, int ms, u8 *out, size_t outlen)
{
	static u8 ev[65536];
	unsigned long long dl = h_now_ns() + (unsigned long long)ms * 1000000ULL;

	for (;;) {
		int n = hn_recv(port, ev, sizeof(ev));

		if (n > 0) {
			const struct nlmsghdr *nlh = (const void *)ev;
			int rem = n;

			for (; nlmsg_ok(nlh, rem); nlh = nlmsg_next(nlh, &rem)) {
				if (nlh->nlmsg_type != g_nl80211_id)
					continue;
				if (gcmd(nlh) != cmd)
					continue;
				if (out)
					memcpy(out, nlh,
					       min_t(size_t, nlh->nlmsg_len, outlen));
				return 0;
			}
			continue;
		}
		if (h_now_ns() > dl)
			return -ETIME;
		msleep(2);
	}
}

/* ===========================================================================
 * Group cfg80211: registration, BSS table, SME
 * ======================================================================== */

static void t_register(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x10);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(d->wiphy);

	T_ASSERT(d->wiphy->registered);
	T_ASSERT(d->wdev.registered);
	T_ASSERT(d->wdev.identifier);
	T_ASSERT(!strncmp(d->ndev->name, "wlan", 4));
	/* mandatory rates were marked at registration */
	T_ASSERT(fake_rates[0].flags & IEEE80211_RATE_MANDATORY_B);
	T_EQ(ieee80211_mandatory_rates(&d->b5) & 1, 1);
	fake_up(d);
	T_EQ(rdev->opencount, 1);
	rtnl_lock();
	(void)dev_change_flags(d->ndev, 0);
	rtnl_unlock();
	T_EQ(rdev->opencount, 0);
	fake_destroy(d);
}

static void t_util(void)
{
	struct cfg80211_chan_def c;
	struct ieee80211_channel ch = CHAN5G(36);
	struct rate_info r = {};
	u8 opc;

	T_EQ(ieee80211_channel_to_frequency(1, NL80211_BAND_2GHZ), 2412);
	T_EQ(ieee80211_channel_to_frequency(14, NL80211_BAND_2GHZ), 2484);
	T_EQ(ieee80211_channel_to_frequency(36, NL80211_BAND_5GHZ), 5180);
	T_EQ(ieee80211_channel_to_frequency(1, NL80211_BAND_6GHZ), 5955);
	T_EQ(ieee80211_channel_to_frequency(2, NL80211_BAND_6GHZ), 5935);
	T_EQ(ieee80211_frequency_to_channel(5955), 1);
	T_EQ(ieee80211_frequency_to_channel(2484), 14);
	T_EQ(ieee80211_frequency_to_channel(5825), 165);
	cfg80211_chandef_create(&c, &ch, NL80211_CHAN_HT40PLUS);
	T_EQ(c.center_freq1, 5190);
	T_ASSERT(cfg80211_chandef_valid(&c));
	c.width = NL80211_CHAN_WIDTH_80;
	c.center_freq1 = 5210;
	T_ASSERT(cfg80211_chandef_valid(&c));
	c.center_freq1 = 5220;
	T_ASSERT(!cfg80211_chandef_valid(&c));
	c.center_freq1 = 5210;
	T_EQ(cfg80211_chandef_primary(&c, NL80211_CHAN_WIDTH_40, NULL), 5190);
	T_ASSERT(ieee80211_chandef_to_operating_class(&c, &opc));
	T_EQ(opc, 128);
	/* bit rates (100 kbit/s) */
	r.flags = RATE_INFO_FLAGS_MCS;
	r.mcs = 7;
	T_EQ(cfg80211_calculate_bitrate(&r), 650);
	r.flags = RATE_INFO_FLAGS_VHT_MCS;
	r.mcs = 9;
	r.nss = 1;
	r.bw = RATE_INFO_BW_80;
	T_EQ(cfg80211_calculate_bitrate(&r), 3900);
	r.flags = RATE_INFO_FLAGS_HE_MCS;
	r.mcs = 11;
	r.nss = 2;
	r.bw = RATE_INFO_BW_160;
	r.he_gi = NL80211_RATE_INFO_HE_GI_0_8;
	T_ASSERT(cfg80211_calculate_bitrate(&r) >= 24000 &&
		 cfg80211_calculate_bitrate(&r) <= 24030);
	/* the header length of a QoS data frame */
	T_EQ(ieee80211_hdrlen(cpu_to_le16(IEEE80211_FTYPE_DATA |
					  IEEE80211_STYPE_QOS_DATA)), 26);
	T_EQ(ieee80211_hdrlen(cpu_to_le16(IEEE80211_FTYPE_CTL |
					  IEEE80211_STYPE_ACK)), 10);
}

static void t_bss_table(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x11);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(d->wiphy);
	static const u8 b1[ETH_ALEN] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x50 };
	struct cfg80211_bss *bss, *f;
	const struct cfg80211_bss_ies *ies;
	u8 bssid[ETH_ALEN];

	/* a beacon, then a probe response of the same BSS: one entry whose
	 * current IEs are the probe response's */
	bss = inform(d, true, b1, "home", 6, NULL, 0, -4000);
	T_ASSERT(bss);
	cfg80211_put_bss(d->wiphy, bss);
	bss = inform(d, false, b1, "home", 6, NULL, 0, -3800);
	T_ASSERT(bss);
	T_EQ(rdev->bss_entries, 1);
	rcu_read_lock();
	ies = rcu_dereference(bss->ies);
	T_ASSERT(ies && !ies->from_beacon);
	T_ASSERT(rcu_dereference(bss->beacon_ies));
	rcu_read_unlock();
	T_EQ(bss->signal, -3800);
	cfg80211_put_bss(d->wiphy, bss);
	f = cfg80211_get_bss(d->wiphy, NULL, b1, (const u8 *)"home", 4,
			     IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
	T_ASSERT(f);
	cfg80211_put_bss(d->wiphy, f);
	T_ASSERT(!cfg80211_get_bss(d->wiphy, NULL, b1, (const u8 *)"other", 5,
				   IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY));
	/* the beacon on the wrong channel goes where its DS element says */
	bss = inform(d, true, (const u8 *)"\x00\x11\x22\x33\x44\x51", "x", 6,
		     NULL, 0, -5000);
	T_ASSERT(bss && bss->channel->center_freq == 2437);
	cfg80211_put_bss(d->wiphy, bss);

	/* aging: 30 s */
	cfg80211_bss_age(rdev, 31);
	cfg80211_bss_expire(rdev);
	T_EQ(rdev->bss_entries, 0);

	/* the cap: 1000 entries */
	for (int i = 0; i < 1100; i++) {
		memcpy(bssid, b1, ETH_ALEN);
		bssid[3] = (u8)(i >> 8);
		bssid[4] = (u8)i;
		bss = inform(d, true, bssid, "many", 1, NULL, 0, -6000);
		if (bss)
			cfg80211_put_bss(d->wiphy, bss);
	}
	T_EQ(rdev->bss_entries, CFG80211_MAX_BSS_ENTRIES);
	bss_flush(d);
	T_EQ(rdev->bss_entries, 0);
	fake_destroy(d);
}

static void t_hidden_ssid(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x12);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(d->wiphy);
	static const u8 h[ETH_ALEN] = { 0x00, 0x22, 0x22, 0x22, 0x22, 0x01 };
	struct cfg80211_bss *beacon, *presp;
	struct cfg80211_internal_bss *ib;

	/* beacon with an empty SSID, then the probe response with it */
	beacon = inform(d, true, h, NULL, 11, NULL, 0, -4500);
	T_ASSERT(beacon);
	presp = inform(d, false, h, "secret", 11, NULL, 0, -4400);
	T_ASSERT(presp && presp != beacon);
	T_EQ(rdev->bss_entries, 2);
	T_ASSERT(presp->hidden_beacon_bss == beacon);
	T_ASSERT(rcu_access_pointer(presp->beacon_ies) ==
		 rcu_access_pointer(beacon->beacon_ies));
	/* a new beacon updates both */
	cfg80211_put_bss(d->wiphy, inform(d, true, h, NULL, 11, NULL, 0, -4300));
	T_ASSERT(rcu_access_pointer(presp->beacon_ies) ==
		 rcu_access_pointer(beacon->beacon_ies));
	/* zeroed SSID of the same length links too */
	cfg80211_put_bss(d->wiphy, beacon);
	cfg80211_put_bss(d->wiphy, presp);
	ib = bss_from_pub(presp);
	(void)ib;
	bss_flush(d);
	T_EQ(rdev->bss_entries, 0);
	fake_destroy(d);
}

static void t_mbssid(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x13);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(d->wiphy);
	static const u8 tx[ETH_ALEN] = { 0x00, 0x33, 0x33, 0x33, 0x33, 0x40 };
	u8 extra[64], *p = extra, *mb_len, *prof_len;
	u8 want[ETH_ALEN];
	struct cfg80211_bss *bss, *nt;

	d->wiphy->support_mbssid = 1;
	/* a Multiple-BSSID element: MaxBSSID indicator 2 (four BSSIDs), one
	 * non-transmitted profile, index 1, SSID "guest" */
	*p++ = WLAN_EID_MULTIPLE_BSSID;
	mb_len = p++;
	*p++ = 2;
	*p++ = 0; /* non-transmitted profile */
	prof_len = p++;
	*p++ = WLAN_EID_NON_TX_BSSID_CAP;
	*p++ = 2;
	*p++ = WLAN_CAPABILITY_ESS;
	*p++ = 0;
	*p++ = WLAN_EID_SSID;
	*p++ = 5;
	memcpy(p, "guest", 5);
	p += 5;
	*p++ = WLAN_EID_MULTI_BSSID_IDX;
	*p++ = 1;
	*p++ = 1;
	*prof_len = (u8)(p - prof_len - 1);
	*mb_len = (u8)(p - mb_len - 1);
	bss = inform(d, true, tx, "main", 36, extra, (size_t)(p - extra), -5000);
	T_ASSERT(bss);
	T_EQ(rdev->bss_entries, 2);
	cfg80211_gen_new_bssid(tx, 2, 1, want);
	nt = cfg80211_get_bss(d->wiphy, NULL, want, (const u8 *)"guest", 5,
			      IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
	T_ASSERT(nt);
	T_ASSERT(nt->transmitted_bss == bss);
	T_EQ(nt->bssid_index, 1);
	T_EQ(nt->max_bssid_indicator, 2);
	/* the merged IEs carry the profile's SSID and the frame's rates */
	rcu_read_lock();
	T_ASSERT(ieee80211_bss_get_elem(nt, WLAN_EID_SUPP_RATES));
	T_ASSERT(!ieee80211_bss_get_elem(nt, WLAN_EID_MULTIPLE_BSSID));
	rcu_read_unlock();
	cfg80211_put_bss(d->wiphy, nt);
	/* unlinking the transmitter takes the non-transmitted one along */
	cfg80211_unlink_bss(d->wiphy, bss);
	T_EQ(rdev->bss_entries, 0);
	cfg80211_put_bss(d->wiphy, bss);
	fake_destroy(d);
}

static void t_ie_fuzz(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x14);
	u8 ies[600], frag[1024], buf[256];
	static const u8 b[ETH_ALEN] = { 0x00, 0x44, 0, 0, 0, 1 };

	d->wiphy->support_mbssid = 1;
	for (int it = 0; it < 30000; it++) {
		size_t len = trand() % sizeof(ies);
		struct cfg80211_inform_bss data = {
			.chan = &d->ch2[trand() % 14], .signal = -5000,
		};
		struct cfg80211_bss *bss;
		const struct element *e;

		for (size_t i = 0; i < len; i++)
			ies[i] = (u8)trand();
		/* sometimes well-formed element headers */
		if (it & 1) {
			size_t pos = 0;

			while (pos + 2 < len) {
				static const u8 ids[] = { 0, 1, 3, 71, 201, 255,
							  221, 61, 192, 7 };

				ies[pos] = ids[trand() % sizeof(ids)];
				ies[pos + 1] = (u8)(trand() % 40);
				pos += 2 + ies[pos + 1];
			}
		}
		bss = cfg80211_inform_bss_data(d->wiphy, &data,
					       (it & 2) ? CFG80211_BSS_FTYPE_BEACON :
							  CFG80211_BSS_FTYPE_PRESP,
					       b, 0, WLAN_CAPABILITY_ESS, 100, ies,
					       len, GFP_KERNEL);
		if (bss)
			cfg80211_put_bss(d->wiphy, bss);
		(void)cfg80211_get_p2p_attr(ies, (unsigned int)len,
					    IEEE80211_P2P_ATTR_DEVICE_INFO, buf,
					    sizeof(buf));
		e = cfg80211_find_elem(WLAN_EID_SSID, ies, (int)len);
		if (e)
			(void)cfg80211_defragment_element(e, ies, len, frag,
							  sizeof(frag),
							  WLAN_EID_FRAGMENT);
		(void)cfg80211_get_ies_channel_number(ies, len, NL80211_BAND_6GHZ);
		(void)ieee80211_ie_split_ric(ies, len, (const u8 *)"\x00\x01", 2,
					     NULL, 0, 0);
	}
	bss_flush(d);
	fake_destroy(d);
}

static int wait_connected(struct wireless_dev *wdev, int ms)
{
	for (int i = 0; i < ms / 2; i++) {
		if (wdev->connected)
			return 0;
		msleep(2);
	}
	return wdev->connected ? 0 : -ETIME;
}

static void t_sme_softmac(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x15);
	static const u8 ap[ETH_ALEN] = { 0x00, 0x55, 0x55, 0x55, 0x55, 0x01 };
	struct cfg80211_connect_params cp = {};
	struct cfg80211_bss *bss;
	int err;

	fake_up(d);
	bss = inform(d, false, ap, "net", 6, NULL, 0, -4000);
	cfg80211_put_bss(d->wiphy, bss);
	cp.ssid = (const u8 *)"net";
	cp.ssid_len = 3;
	cp.privacy = true; /* the beacon advertises privacy */
	cp.auth_type = NL80211_AUTHTYPE_AUTOMATIC;
	wiphy_lock(d->wiphy);
	err = cfg80211_connect(wiphy_to_rdev(d->wiphy), d->ndev, &cp, NULL, NULL);
	wiphy_unlock(d->wiphy);
	T_EQ(err, 0);
	/* auth -> response -> assoc -> response -> connected */
	err = wait_connected(&d->wdev, 2000);
	if (err)
		kprintf("  auths %d assocs %d scans %d pending %d\n", d->auths,
			d->assocs, d->scans, d->pending);
	T_EQ(err, 0);
	T_EQ(d->auths, 1);
	T_EQ(d->assocs, 1);
	T_ASSERT(ether_addr_equal(d->wdev.u.client.connected_addr, ap));
	T_ASSERT(d->wdev.links[0].client.current_bss);
	T_EQ(atomic_read(&d->wdev.links[0].client.current_bss->hold), 1);
	/* held: aging does not remove it */
	cfg80211_bss_age(wiphy_to_rdev(d->wiphy), 60);
	cfg80211_bss_expire(wiphy_to_rdev(d->wiphy));
	T_EQ(wiphy_to_rdev(d->wiphy)->bss_entries, 1);
	/* the interface going down disconnects */
	rtnl_lock();
	(void)dev_change_flags(d->ndev, 0);
	rtnl_unlock();
	T_ASSERT(!d->wdev.connected);
	T_EQ(d->deauths, 1);
	T_ASSERT(!d->wdev.links[0].client.current_bss);
	cfg80211_bss_expire(wiphy_to_rdev(d->wiphy));
	T_EQ(wiphy_to_rdev(d->wiphy)->bss_entries, 0);

	/* an unknown network: the SME scans first, then connects */
	fake_up(d);
	cp.ssid = (const u8 *)"far";
	cp.ssid_len = 3;
	wiphy_lock(d->wiphy);
	err = cfg80211_connect(wiphy_to_rdev(d->wiphy), d->ndev, &cp, NULL, NULL);
	wiphy_unlock(d->wiphy);
	T_EQ(err, 0);
	T_EQ(d->scans, 1);
	T_ASSERT(d->scan_req);
	T_EQ(d->scan_req->n_ssids, 1);
	T_EQ(d->scan_req->ssids[0].ssid_len, 3);
	{
		struct cfg80211_scan_info info = {};
		static const u8 far[ETH_ALEN] = { 0x00, 0x55, 0x55, 0x55, 0x55, 0x02 };

		cfg80211_put_bss(d->wiphy, inform(d, false, far, "far", 11, NULL,
						  0, -6000));
		cfg80211_scan_done(d->scan_req, &info);
		d->scan_req = NULL;
		T_EQ(wait_connected(&d->wdev, 2000), 0);
		T_ASSERT(ether_addr_equal(d->wdev.u.client.connected_addr, far));
	}
	T_EQ(d->auths, 2);
	T_EQ(d->assocs, 2);
	/* user space disconnects */
	wiphy_lock(d->wiphy);
	T_EQ(cfg80211_disconnect(wiphy_to_rdev(d->wiphy), d->ndev,
				 WLAN_REASON_DEAUTH_LEAVING, true), 0);
	wiphy_unlock(d->wiphy);
	T_ASSERT(!d->wdev.connected);
	T_EQ(d->deauths, 2);
	fake_destroy(d);
}

static void t_sme_fullmac(void)
{
	struct fake_drv *d = fake_create(true, 0, 0x16);
	static const u8 ap[ETH_ALEN] = { 0x02, 0xfb, 0, 0, 0, 1 };
	struct cfg80211_connect_params cp = {};
	struct cfg80211_bss *bss;
	int err;

	fake_up(d);
	bss = inform(d, true, ap, "fm", 1, NULL, 0, -4000);
	cfg80211_put_bss(d->wiphy, bss);
	cp.ssid = (const u8 *)"fm";
	cp.ssid_len = 2;
	wiphy_lock(d->wiphy);
	err = cfg80211_connect(wiphy_to_rdev(d->wiphy), d->ndev, &cp, NULL, NULL);
	wiphy_unlock(d->wiphy);
	T_EQ(err, 0);
	T_EQ(d->connects, 1);
	T_EQ(wait_connected(&d->wdev, 2000), 0);
	T_ASSERT(d->wdev.links[0].client.current_bss);
	/* the driver reports the loss */
	cfg80211_disconnected(d->ndev, WLAN_REASON_DEAUTH_LEAVING, NULL, 0, false,
			      GFP_ATOMIC);
	for (int i = 0; i < 1000 && d->wdev.connected; i++)
		msleep(2);
	T_ASSERT(!d->wdev.connected);
	fake_destroy(d);
}

/* ===========================================================================
 * Group nl80211
 * ======================================================================== */

/* what wpa_supplicant's capability parser looks at */
struct capa {
	int msgs;
	int wiphy;
	char name[32];
	u32 iftypes;
	int auth_cmd, assoc_cmd, connect_cmd, new_key_cmd, frame_cmd, roc_cmd,
	    start_ap_cmd, set_station_cmd;
	int n_ciphers;
	int bands, freqs, rates, ht, vht, he;
	int max_scan_ssids, max_scan_ie_len;
	int feature_flags, ext_features;
	int combs, tx_types, rx_types, ext_capa;
	int offchan, max_roc, protocol_features;
};

static void capa_band(struct capa *c, const struct nlattr *band)
{
	struct nlattr *tb[NL80211_BAND_ATTR_MAX + 1];
	const struct nlattr *f;
	int rem;

	T_EQ(nla_parse_nested_deprecated(tb, NL80211_BAND_ATTR_MAX, band, NULL,
					 NULL), 0);
	c->bands++;
	if (tb[NL80211_BAND_ATTR_HT_CAPA])
		c->ht++;
	if (tb[NL80211_BAND_ATTR_VHT_CAPA])
		c->vht++;
	if (tb[NL80211_BAND_ATTR_IFTYPE_DATA])
		c->he++;
	if (tb[NL80211_BAND_ATTR_FREQS]) {
		nla_for_each_nested(f, tb[NL80211_BAND_ATTR_FREQS], rem) {
			struct nlattr *ft[NL80211_FREQUENCY_ATTR_MAX + 1];

			T_EQ(nla_parse_nested_deprecated(ft, NL80211_FREQUENCY_ATTR_MAX,
							 f, NULL, NULL), 0);
			T_ASSERT(ft[NL80211_FREQUENCY_ATTR_FREQ]);
			c->freqs++;
		}
	}
	if (tb[NL80211_BAND_ATTR_RATES]) {
		nla_for_each_nested(f, tb[NL80211_BAND_ATTR_RATES], rem)
			c->rates++;
	}
}

static void capa_cb(const struct nlmsghdr *nlh, void *ctx)
{
	struct capa *c = ctx;
	struct nlattr *tb[NL80211_ATTR_MAX + 1];
	const struct nlattr *a;
	int rem;

	if (nlh->nlmsg_type != g_nl80211_id)
		return;
	T_EQ(nla_parse_deprecated(tb, NL80211_ATTR_MAX,
				  nlmsg_attrdata(nlh, GENL_HDRLEN),
				  nlmsg_attrlen(nlh, GENL_HDRLEN), NULL, NULL), 0);
	c->msgs++;
	if (tb[NL80211_ATTR_WIPHY])
		c->wiphy = (int)nla_get_u32(tb[NL80211_ATTR_WIPHY]);
	if (tb[NL80211_ATTR_WIPHY_NAME])
		nla_strscpy(c->name, tb[NL80211_ATTR_WIPHY_NAME], sizeof(c->name));
	if (tb[NL80211_ATTR_MAX_NUM_SCAN_SSIDS])
		c->max_scan_ssids = nla_get_u8(tb[NL80211_ATTR_MAX_NUM_SCAN_SSIDS]);
	if (tb[NL80211_ATTR_MAX_SCAN_IE_LEN])
		c->max_scan_ie_len = nla_get_u16(tb[NL80211_ATTR_MAX_SCAN_IE_LEN]);
	if (tb[NL80211_ATTR_SUPPORTED_IFTYPES]) {
		nla_for_each_nested(a, tb[NL80211_ATTR_SUPPORTED_IFTYPES], rem)
			c->iftypes |= BIT(nla_type(a));
	}
	if (tb[NL80211_ATTR_SUPPORTED_COMMANDS]) {
		nla_for_each_nested(a, tb[NL80211_ATTR_SUPPORTED_COMMANDS], rem) {
			switch (nla_get_u32(a)) {
			case NL80211_CMD_AUTHENTICATE:
				c->auth_cmd = 1;
				break;
			case NL80211_CMD_ASSOCIATE:
				c->assoc_cmd = 1;
				break;
			case NL80211_CMD_CONNECT:
				c->connect_cmd = 1;
				break;
			case NL80211_CMD_NEW_KEY:
				c->new_key_cmd = 1;
				break;
			case NL80211_CMD_FRAME:
				c->frame_cmd = 1;
				break;
			case NL80211_CMD_REMAIN_ON_CHANNEL:
				c->roc_cmd = 1;
				break;
			case NL80211_CMD_START_AP:
				c->start_ap_cmd = 1;
				break;
			default:
				break;
			}
		}
	}
	if (tb[NL80211_ATTR_CIPHER_SUITES])
		c->n_ciphers = nla_len(tb[NL80211_ATTR_CIPHER_SUITES]) / 4;
	if (tb[NL80211_ATTR_WIPHY_BANDS]) {
		nla_for_each_nested(a, tb[NL80211_ATTR_WIPHY_BANDS], rem)
			capa_band(c, a);
	}
	if (tb[NL80211_ATTR_FEATURE_FLAGS])
		c->feature_flags = 1;
	if (tb[NL80211_ATTR_EXT_FEATURES])
		c->ext_features = nla_len(tb[NL80211_ATTR_EXT_FEATURES]);
	if (tb[NL80211_ATTR_INTERFACE_COMBINATIONS])
		c->combs = 1;
	if (tb[NL80211_ATTR_TX_FRAME_TYPES])
		c->tx_types = 1;
	if (tb[NL80211_ATTR_RX_FRAME_TYPES])
		c->rx_types = 1;
	if (tb[NL80211_ATTR_EXT_CAPA] && tb[NL80211_ATTR_EXT_CAPA_MASK])
		c->ext_capa = 1;
	if (tb[NL80211_ATTR_OFFCHANNEL_TX_OK])
		c->offchan = 1;
	if (tb[NL80211_ATTR_MAX_REMAIN_ON_CHANNEL_DURATION])
		c->max_roc = 1;
	if (tb[NL80211_ATTR_PROTOCOL_FEATURES])
		c->protocol_features =
			(int)nla_get_u32(tb[NL80211_ATTR_PROTOCOL_FEATURES]);
}

static struct fake_drv *g_d; /* the SoftMAC device of the nl80211 group */
static u32 g_port, g_events;

static void t_nl_features(void)
{
	struct nlb b;
	struct capa c = {};

	resolve_family(g_port);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_PROTOCOL_FEATURES);
	T_EQ(nl_req(g_port, &b, capa_cb, &c), 0);
	T_EQ(c.protocol_features, NL80211_PROTOCOL_FEATURE_SPLIT_WIPHY_DUMP);
}

static void t_nl_wiphy_dump(void)
{
	struct nlb b;
	struct capa c = {};
	int batches = hn_dump_batches;

	/* split dump of one wiphy, the way wpa_supplicant asks */
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_WIPHY);
	nlb_flag(&b, NL80211_ATTR_SPLIT_WIPHY_DUMP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, capa_cb, &c), 0);
	T_ASSERT(c.msgs >= 5);
	T_ASSERT(hn_dump_batches > batches);
	T_EQ(c.wiphy, wiphy_to_rdev(g_d->wiphy)->wiphy_idx);
	T_ASSERT(!strncmp(c.name, "phy", 3));
	T_ASSERT(c.iftypes & BIT(NL80211_IFTYPE_STATION));
	T_ASSERT(c.iftypes & BIT(NL80211_IFTYPE_AP));
	T_ASSERT(c.auth_cmd && c.assoc_cmd && c.connect_cmd && c.new_key_cmd);
	T_ASSERT(c.frame_cmd && c.roc_cmd && c.start_ap_cmd);
	T_EQ(c.n_ciphers, (int)ARRAY_SIZE(fake_ciphers));
	T_EQ(c.bands, 3);
	T_EQ(c.freqs, 14 + 25 + 59);
	T_EQ(c.rates, 12 + 8 + 8);
	T_EQ(c.ht, 2);
	T_EQ(c.vht, 1);
	T_EQ(c.he, 1);
	T_EQ(c.max_scan_ssids, 4);
	T_EQ(c.max_scan_ie_len, 512);
	T_ASSERT(c.feature_flags && c.ext_features > 0);
	T_ASSERT(c.combs && c.tx_types && c.rx_types && c.ext_capa);
	T_ASSERT(c.max_roc);

	/* the non-split form, all at once (iw's old request) */
	memset(&c, 0, sizeof(c));
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_WIPHY);
	nlb_u32(&b, NL80211_ATTR_WIPHY, (u32)wiphy_to_rdev(g_d->wiphy)->wiphy_idx);
	T_EQ(nl_req(g_port, &b, capa_cb, &c), 0);
	T_EQ(c.msgs, 1);
	T_EQ(c.bands, 3);
	T_EQ(c.freqs, 14 + 25 + 59);

	/* an unsplit dump of every wiphy */
	memset(&c, 0, sizeof(c));
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_WIPHY);
	T_EQ(nl_req(g_port, &b, capa_cb, &c), 0);
	T_ASSERT(c.msgs >= 1);
}

static void iface_cb(const struct nlmsghdr *nlh, void *ctx)
{
	int *n = ctx;
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_IFTYPE);

	if (a)
		(*n)++;
}

static void t_nl_interface(void)
{
	struct nlb b;
	int n = 0;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, iface_cb, &n), 0);
	T_EQ(n, 1);
	n = 0;
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_INTERFACE);
	T_EQ(nl_req(g_port, &b, iface_cb, &n), 0);
	T_ASSERT(n >= 1);
	/* station -> AP -> station, with the notification */
	hn_drain(g_events);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->wdev.iftype, NL80211_IFTYPE_AP);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_SET_INTERFACE, 500, NULL, 0), 0);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_STATION);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	/* an unknown interface */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, 999);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -ENODEV);

	/* 4-address mode: only where the wiphy offers it (a client with
	 * WIPHY_FLAG_4ADDR_STATION, an AP VLAN with WIPHY_FLAG_4ADDR_AP);
	 * turning it off is always allowed */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u8(&b, NL80211_ATTR_4ADDR, 1);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EOPNOTSUPP);
	T_ASSERT(!g_d->wdev.use_4addr);
	g_d->wiphy->flags |= WIPHY_FLAG_4ADDR_STATION;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u8(&b, NL80211_ATTR_4ADDR, 1);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(g_d->wdev.use_4addr);
	/* an interface in 4-address mode cannot become an AP */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
	nlb_u8(&b, NL80211_ATTR_4ADDR, 1);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EOPNOTSUPP);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u8(&b, NL80211_ATTR_4ADDR, 0);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(!g_d->wdev.use_4addr);
	g_d->wiphy->flags &= ~WIPHY_FLAG_4ADDR_STATION;
	/* an AP VLAN where the wiphy has none (no AP_VLAN interface mode,
	 * no 4-address AP) */
	T_ASSERT(!cfg80211_iftype_allowed(g_d->wiphy, NL80211_IFTYPE_AP_VLAN,
					  false, 0));
	T_ASSERT(!cfg80211_iftype_allowed(g_d->wiphy, NL80211_IFTYPE_AP_VLAN,
					  true, 0));
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_IFNAME, "vlan9", 6);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP_VLAN);
	nlb_u8(&b, NL80211_ATTR_4ADDR, 1);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EOPNOTSUPP);
	/* an AP VLAN as a software interface type: always allowed in the
	 * combinations, with 4-address mode where the wiphy offers it */
	g_d->wiphy->software_iftypes |= BIT(NL80211_IFTYPE_AP_VLAN);
	T_ASSERT(cfg80211_iftype_allowed(g_d->wiphy, NL80211_IFTYPE_AP_VLAN,
					 false, 1));
	g_d->wiphy->software_iftypes &= ~BIT(NL80211_IFTYPE_AP_VLAN);
	g_d->wiphy->flags |= WIPHY_FLAG_4ADDR_AP;
	T_ASSERT(cfg80211_iftype_allowed(g_d->wiphy, NL80211_IFTYPE_AP_VLAN,
					 true, 0));
	T_ASSERT(cfg80211_iftype_allowed(g_d->wiphy, NL80211_IFTYPE_AP_VLAN,
					 false, 1));
	g_d->wiphy->flags &= ~WIPHY_FLAG_4ADDR_AP;
}

static void scan_cb(const struct nlmsghdr *nlh, void *ctx)
{
	int *n = ctx;
	struct nlattr *bss[NL80211_BSS_MAX + 1];
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_BSS);

	if (!a)
		return;
	T_EQ(nla_parse_nested_deprecated(bss, NL80211_BSS_MAX, a, NULL, NULL), 0);
	T_ASSERT(bss[NL80211_BSS_BSSID] && bss[NL80211_BSS_FREQUENCY]);
	T_ASSERT(bss[NL80211_BSS_INFORMATION_ELEMENTS]);
	T_ASSERT(bss[NL80211_BSS_SIGNAL_MBM]);
	T_ASSERT(bss[NL80211_BSS_LAST_SEEN_BOOTTIME]);
	T_ASSERT(bss[NL80211_BSS_SEEN_MS_AGO]);
	(*n)++;
}

static int enabled_channels(struct fake_drv *d)
{
	int n = 0;

	for (int i = 0; i < 14; i++)
		n += !(d->ch2[i].flags & IEEE80211_CHAN_DISABLED);
	for (int i = 0; i < 25; i++)
		n += !(d->ch5[i].flags & IEEE80211_CHAN_DISABLED);
	for (int i = 0; i < 59; i++)
		n += !(d->ch6[i].flags & IEEE80211_CHAN_DISABLED);
	return n;
}

static void t_nl_scan(void)
{
	struct nlb b;
	struct nlattr *n;
	int found = 0;
	static const u8 ap[ETH_ALEN] = { 0x00, 0x66, 0x66, 0x66, 0x66, 0x01 };
	struct cfg80211_scan_info info = {};

	hn_drain(g_events);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "lab", 3);
	nlb_put(&b, 2, NULL, 0);
	nlb_nest_end(&b, n);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
	nlb_u32(&b, 1, 2412);
	nlb_u32(&b, 2, 5180);
	nlb_nest_end(&b, n);
	nlb_put(&b, NL80211_ATTR_IE, "\xdd\x04\x00\x50\xf2\x01", 6);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(g_d->scan_req);
	T_EQ(g_d->scan_req->n_ssids, 2);
	T_EQ(g_d->scan_req->n_channels, 2);
	T_EQ(g_d->scan_req->ie_len, 6);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_TRIGGER_SCAN, 500, NULL, 0), 0);
	/* busy */
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EBUSY);
	cfg80211_put_bss(g_d->wiphy, inform(g_d, false, ap, "lab", 1, NULL, 0, -4100));
	cfg80211_scan_done(g_d->scan_req, &info);
	g_d->scan_req = NULL;
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 1000, NULL, 0), 0);
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, scan_cb, &found), 0);
	T_EQ(found, 1);
	/* a scan aborted by user space */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	/* every channel the regulatory domain leaves enabled */
	T_EQ(g_d->scan_req->n_channels, enabled_channels(g_d));
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_ABORT_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_SCAN_ABORTED, 1000, NULL, 0), 0);
}

static void split_flag(struct wiphy *wiphy)
{
	wiphy->flags |= WIPHY_FLAG_SPLIT_SCAN_6GHZ;
}

static int split_trigger(struct fake_drv *d, const char *ssid, u32 flags,
			 const u8 *bssid, const u32 *freqs, int n_freqs)
{
	struct nlb b;
	struct nlattr *n;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)d->ndev->ifindex);
	if (ssid) {
		n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
		nlb_put(&b, 1, ssid, (int)strlen(ssid));
		nlb_nest_end(&b, n);
	}
	if (n_freqs) {
		n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
		for (int i = 0; i < n_freqs; i++)
			nlb_u32(&b, i + 1, freqs[i]);
		nlb_nest_end(&b, n);
	}
	if (flags)
		nlb_u32(&b, NL80211_ATTR_SCAN_FLAGS, flags);
	if (bssid)
		nlb_put(&b, NL80211_ATTR_BSSID, bssid, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_IE, "\xdd\x04\x00\x50\xf2\x01", 6);
	return nl_req(g_port, &b, NULL, NULL);
}

/* the driver reports its part done; the core's work ran when this returns */
static void split_done(struct fake_drv *d, u64 tsf, bool aborted)
{
	struct cfg80211_scan_info info = { .scan_start_tsf = tsf,
					   .aborted = aborted };
	struct cfg80211_scan_request *req = d->scan_req;

	T_ASSERT(req);
	d->scan_req = NULL;
	wiphy_lock(d->wiphy);
	cfg80211_scan_done(req, &info);
	wiphy_unlock(d->wiphy);
	flush_work(&wiphy_to_rdev(d->wiphy)->wiphy_work);
}

static bool split_scans(struct fake_drv *d, int freq)
{
	for (u32 i = 0; i < d->scan_req->n_channels; i++)
		if ((int)d->scan_req->channels[i]->center_freq == freq)
			return true;
	return false;
}

/* a 2.4 GHz access point whose report names its 6 GHz radios */
static void split_ap(struct fake_drv *d, u8 last, const char *ssid,
		     const u8 *rnr, size_t len)
{
	u8 ap[ETH_ALEN] = { 0x00, 0x61, 0x61, 0x61, 0x61, last };

	cfg80211_put_bss(d->wiphy, inform(d, true, ap, ssid, 1, rnr, len, -4100));
}

/* 6 GHz channels go to a driver that wants them so in a second scan */
static void t_nl_scan_split(void)
{
	static const u8 coloc[ETH_ALEN] = { 0x00, 0x62, 0x62, 0x62, 0x62, 0x05 };
	/* channel 9 (6 GHz, 20 MHz, not a preferred one): one network of
	 * the same name, on the same device; 13 byte entries */
	u8 rnr[] = { WLAN_EID_REDUCED_NEIGHBOR_REPORT, 4 + 13,
		     0x00, 13, 131, 9,
		     0xff, 0x00, 0x62, 0x62, 0x62, 0x62, 0x05,
		     0, 0, 0, 0, /* short SSID, set below */
		     0x40 | 0x02 | 0x20, 0x10 };
	/* the 8 byte kind, all of its kind reported; channel 5 (preferred) */
	static const u8 rnr8[] = { WLAN_EID_REDUCED_NEIGHBOR_REPORT, 4 + 8,
				   0x00, 8, 131, 5,
				   0xff, 0x00, 0x62, 0x62, 0x62, 0x62, 0x06,
				   0x40 | 0x02 | 0x10 };
	static const u8 bad[] = { WLAN_EID_REDUCED_NEIGHBOR_REPORT, 6,
				  0xf0, 13, 131, 9, 1, 2 };
	const u32 cf = NL80211_SCAN_FLAG_COLOCATED_6GHZ;
	const u32 only6[] = { 5955, 5975, 5995 }, only2[] = { 2412 };
	u32 shrt = cpu_to_le32(~crc32_le(~0U, (const u8 *)"six", 3));
	struct fake_drv *d;
	int n6 = 0, npsc = 0, s0;

	memcpy(rnr + 13, &shrt, 4);
	g_pre_register = split_flag;
	d = fake_create(false, 0, 0x21);
	g_pre_register = NULL;
	fake_up(d);
	for (int i = 0; i < 59; i++) {
		if (d->ch6[i].flags & IEEE80211_CHAN_DISABLED)
			continue;
		n6++;
		npsc += cfg80211_channel_is_psc(&d->ch6[i]);
	}
	if (!n6) {
		/* the running domain has no 6 GHz: open it for the test */
		for (int i = 0; i < 59; i++) {
			d->ch6[i].flags = 0;
			npsc += cfg80211_channel_is_psc(&d->ch6[i]);
		}
		n6 = 59;
	}
	T_EQ(npsc, 15);
	hn_drain(g_events);

	/* all channels: 2.4/5 GHz first, then all of 6 GHz; one result */
	T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_TRIGGER_SCAN, 500, NULL, 0), 0);
	T_ASSERT(!d->scan_req->scan_6ghz && d->scan_req->first_part);
	T_EQ(d->scan_req->n_channels, enabled_channels(d) - n6);
	T_EQ(d->scan_req->ie_len, 6);
	T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), -EBUSY);
	split_done(d, 1234, false);
	T_ASSERT(d->scan_req && d->scan_req->scan_6ghz);
	T_ASSERT(!d->scan_req->first_part);
	T_EQ(d->scan_req->n_channels, n6);
	T_EQ(d->scan_req->n_ssids, 1);
	T_EQ(memcmp(d->scan_req->ie, "\xdd\x04\x00\x50\xf2\x01", 6), 0);
	T_ASSERT(nl_wait_cmd(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 50, NULL, 0) != 0);
	split_done(d, 9999, false);
	T_ASSERT(!d->scan_req);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 500, NULL, 0), 0);

	/* co-located only: the preferred channels and the reported one */
	split_ap(d, 1, "six", rnr, sizeof(rnr));
	split_ap(d, 2, "broken", bad, sizeof(bad));
	T_EQ(split_trigger(d, "", cf, NULL, NULL, 0), 0);
	split_done(d, 0, false);
	T_EQ(d->scan_req->n_channels, 16);
	T_ASSERT(split_scans(d, 5995));
	T_EQ(d->scan_req->n_6ghz_params, 1);
	T_EQ(memcmp(d->scan_req->scan_6ghz_params[0].bssid, coloc, ETH_ALEN), 0);
	T_EQ(d->scan_req->channels[d->scan_req->scan_6ghz_params[0].channel_idx]
		     ->center_freq, 5995);
	T_ASSERT(d->scan_req->scan_6ghz_params[0].short_ssid_valid);
	T_EQ(d->scan_req->scan_6ghz_params[0].short_ssid, le32_to_cpu(shrt));
	T_ASSERT(d->scan_req->scan_6ghz_params[0].unsolicited_probe);
	T_EQ(d->scan_req->scan_6ghz_params[0].psd_20, 0x10);
	split_done(d, 0, false);
	/* another network looked for: the reported one is not */
	T_EQ(split_trigger(d, "other", cf, NULL, NULL, 0), 0);
	split_done(d, 0, false);
	T_EQ(d->scan_req->n_channels, 15);
	T_EQ(d->scan_req->n_6ghz_params, 0);
	split_done(d, 0, false);
	/* this one, and its access point says it named all there are */
	split_ap(d, 3, "all", rnr8, sizeof(rnr8));
	T_EQ(split_trigger(d, "all", cf, NULL, NULL, 0), 0);
	split_done(d, 0, false);
	T_EQ(d->scan_req->n_channels, 1);
	T_ASSERT(split_scans(d, 5975));
	T_ASSERT(d->scan_req->scan_6ghz_params[0].psc_no_listen);
	split_done(d, 0, false);
	/* one access point */
	T_EQ(split_trigger(d, "", cf, coloc, NULL, 0), 0);
	split_done(d, 0, false);
	T_EQ(d->scan_req->n_6ghz_params, 1);
	split_done(d, 0, false);

	/* only 6 GHz channels asked for: one part; only 2.4 GHz: no second */
	T_EQ(split_trigger(d, "", 0, NULL, only6, 3), 0);
	T_ASSERT(d->scan_req->scan_6ghz && d->scan_req->first_part);
	T_EQ(d->scan_req->n_channels, 3);
	split_done(d, 0, false);
	T_ASSERT(!d->scan_req);
	T_EQ(split_trigger(d, NULL, 0, NULL, only2, 1), 0);
	T_EQ(d->scan_req->n_channels, 1);
	split_done(d, 0, false);
	T_ASSERT(!d->scan_req);

	/* the first part aborted: no second */
	hn_drain(g_events);
	T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), 0);
	split_done(d, 0, true);
	T_ASSERT(!d->scan_req);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_SCAN_ABORTED, 500, NULL, 0), 0);
	/* the driver refuses the second: what there is gets reported */
	T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), 0);
	d->scan_err = -EIO;
	split_done(d, 0, false);
	T_ASSERT(!d->scan_req);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 500, NULL, 0), 0);
	/* it refuses all: the error, and the next scan starts */
	s0 = d->scans;
	T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), -EIO);
	T_EQ(split_trigger(d, "", 0, NULL, only6, 3), -EIO);
	T_EQ(d->scans, s0 + 2);
	d->scan_err = 0;

	/* the interface goes down in either part; the driver reports the
	 * end only afterwards */
	for (int part = 0; part < 2; part++) {
		T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), 0);
		if (part)
			split_done(d, 0, false);
		rtnl_lock();
		T_EQ(dev_change_flags(d->ndev, 0), 0);
		rtnl_unlock();
		T_EQ(nl_wait_cmd(g_events, NL80211_CMD_SCAN_ABORTED, 500, NULL, 0), 0);
		split_done(d, 0, true);
		fake_up(d);
	}
	/* and all is well again */
	T_EQ(split_trigger(d, "", 0, NULL, NULL, 0), 0);
	split_done(d, 0, false);
	split_done(d, 0, false);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 500, NULL, 0), 0);
	fake_destroy(d);
}

static void sta_cb(const struct nlmsghdr *nlh, void *ctx)
{
	int *n = ctx;
	struct nlattr *si[NL80211_STA_INFO_MAX + 1];
	struct nlattr *ri[NL80211_RATE_INFO_MAX + 1];
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_STA_INFO);

	if (!a)
		return;
	T_EQ(nla_parse_nested_deprecated(si, NL80211_STA_INFO_MAX, a, NULL, NULL), 0);
	T_ASSERT(si[NL80211_STA_INFO_SIGNAL]);
	T_EQ((s8)nla_get_u8(si[NL80211_STA_INFO_SIGNAL]), -52);
	T_ASSERT(si[NL80211_STA_INFO_TX_BITRATE] && si[NL80211_STA_INFO_RX_BYTES64]);
	T_EQ(nla_parse_nested_deprecated(ri, NL80211_RATE_INFO_MAX,
					 si[NL80211_STA_INFO_TX_BITRATE], NULL, NULL), 0);
	T_ASSERT(ri[NL80211_RATE_INFO_BITRATE32] && ri[NL80211_RATE_INFO_VHT_MCS]);
	T_EQ(nla_get_u32(ri[NL80211_RATE_INFO_BITRATE32]), 8667);
	(*n)++;
}

static void t_nl_connect_wpa(void)
{
	static const u8 ap[ETH_ALEN] = { 0x00, 0x77, 0x77, 0x77, 0x77, 0x01 };
	u8 ev[512];
	struct nlb b;
	struct nlattr *k;
	u32 ciph = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_PSK;
	struct nl80211_sta_flag_update fl = {
		.mask = BIT(NL80211_STA_FLAG_AUTHORIZED),
		.set = BIT(NL80211_STA_FLAG_AUTHORIZED),
	};
	static const u8 rsn[] = { 0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
				  0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				  0x00, 0x0f, 0xac, 0x02, 0x00, 0x00 };
	u8 keydata[16];
	int n = 0;

	cfg80211_put_bss(g_d->wiphy, inform(g_d, true, ap, "wpa", 6, rsn,
					    sizeof(rsn), -3900));
	hn_drain(g_events);
	/* the steps of wpa_supplicant's own SME */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_AUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, 2437);
	nlb_put(&b, NL80211_ATTR_SSID, "wpa", 3);
	nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_AUTHENTICATE, 1000, ev,
			    sizeof(ev)), 0);
	T_ASSERT(gattr((void *)ev, NL80211_ATTR_FRAME));
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_ASSOCIATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, 2437);
	nlb_put(&b, NL80211_ATTR_SSID, "wpa", 3);
	nlb_put(&b, NL80211_ATTR_IE, rsn, sizeof(rsn));
	nlb_u32(&b, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
	nlb_put(&b, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &ciph, 4);
	nlb_u32(&b, NL80211_ATTR_CIPHER_SUITE_GROUP, ciph);
	nlb_put(&b, NL80211_ATTR_AKM_SUITES, &akm, 4);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT_OVER_NL80211);
	nlb_flag(&b, NL80211_ATTR_SOCKET_OWNER);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_ASSOCIATE, 1000, NULL, 0), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_CONNECT, 1000, ev, sizeof(ev)), 0);
	T_EQ(nla_get_u16(gattr((void *)ev, NL80211_ATTR_STATUS_CODE)), 0);
	T_ASSERT(g_d->wdev.connected);
	T_EQ(g_d->wdev.conn_owner_nlportid, g_port);
	/* EAPOL over nl80211 to the owner */
	{
		u8 frame[ETH_HLEN + 4];
		struct sk_buff *skb = dev_alloc_skb(64);

		memcpy(frame, g_d->ndev->dev_addr, ETH_ALEN);
		memcpy(frame + ETH_ALEN, ap, ETH_ALEN);
		frame[12] = 0x88;
		frame[13] = 0x8e;
		memcpy(frame + ETH_HLEN, "\x02\x03\x00\x00", 4);
		memcpy(skb_put(skb, sizeof(frame)), frame, sizeof(frame));
		T_ASSERT(cfg80211_rx_control_port(g_d->ndev, skb, true, -1));
		kfree_skb(skb);
		T_EQ(nl_wait_cmd(g_port, NL80211_CMD_CONTROL_PORT_FRAME, 500,
				    ev, sizeof(ev)), 0);
		T_EQ(nla_get_u16(gattr((void *)ev,
				       NL80211_ATTR_CONTROL_PORT_ETHERTYPE)),
		     ETH_P_PAE);
		T_EQ(nla_len(gattr((void *)ev, NL80211_ATTR_FRAME)), 4);
	}
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONTROL_PORT_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_put(&b, NL80211_ATTR_FRAME, "\x01\x03\x00\x00", 4);
	nlb_flag(&b, NL80211_ATTR_DONT_WAIT_FOR_ACK);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->ctrl_tx, 1);
	/* the pairwise and group keys */
	for (int i = 0; i < 16; i++)
		keydata[i] = (u8)(0xa0 + i);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, keydata, 16);
	nlb_u32(&b, NL80211_KEY_CIPHER, WLAN_CIPHER_SUITE_CCMP);
	nlb_u8(&b, NL80211_KEY_IDX, 0);
	nlb_put(&b, NL80211_KEY_SEQ, "\0\0\0\0\0\0", 6);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->keys, 1);
	T_EQ(g_d->key_len, 16);
	T_EQ(g_d->key[15], 0xaf);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, keydata, 16);
	nlb_u32(&b, NL80211_KEY_CIPHER, WLAN_CIPHER_SUITE_CCMP);
	nlb_u8(&b, NL80211_KEY_IDX, 1);
	nlb_flag(&b, NL80211_KEY_DEFAULT);
	k = (nlb_nest_end(&b, k), k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->keys, 2);
	/* a key of the wrong length */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, keydata, 15);
	nlb_u32(&b, NL80211_KEY_CIPHER, WLAN_CIPHER_SUITE_CCMP);
	nlb_u8(&b, NL80211_KEY_IDX, 1);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EINVAL);
	/* the group key's sequence counter */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u8(&b, NL80211_ATTR_KEY_IDX, 1);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	/* authorize the port */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_STA_FLAGS2, &fl, sizeof(fl));
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(g_d->authorized);
	/* signal_poll */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	T_EQ(nl_req(g_port, &b, sta_cb, &n), 0);
	T_EQ(n, 1);
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, sta_cb, &n), 0);
	T_EQ(n, 2);
	/* link monitoring, power save, PMKSA */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_CQM);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	k = nlb_nest(&b, NL80211_ATTR_CQM);
	{
		s32 thold = -75;

		nlb_put(&b, NL80211_ATTR_CQM_RSSI_THOLD, &thold, 4);
	}
	nlb_u32(&b, NL80211_ATTR_CQM_RSSI_HYST, 4);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->cqm_calls, 1);
	cfg80211_cqm_rssi_notify(g_d->ndev, NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW,
				 -80, GFP_ATOMIC);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_NOTIFY_CQM, 1000, NULL, 0), 0);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_POWER_SAVE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_PS_STATE, NL80211_PS_ENABLED);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(g_d->wdev.ps);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_PMKSA);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_PMKID, keydata, 16);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->pmksa, 1);
	/* Michael MIC failure event */
	cfg80211_michael_mic_failure(g_d->ndev, ap, NL80211_KEYTYPE_GROUP, 1,
				     NULL, GFP_ATOMIC);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_MICHAEL_MIC_FAILURE, 500, NULL,
			    0), 0);
	/* deauthenticate: the frame event and the disconnect */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEAUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, ap, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_REASON_CODE, WLAN_REASON_DEAUTH_LEAVING);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_DEAUTHENTICATE, 1000, NULL, 0), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_DISCONNECT, 1000, NULL, 0), 0);
	T_ASSERT(!g_d->wdev.connected);
	T_ASSERT(g_d->delkeys >= 6);
	/* keys need a connection */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, keydata, 16);
	nlb_u32(&b, NL80211_KEY_CIPHER, WLAN_CIPHER_SUITE_CCMP);
	nlb_u8(&b, NL80211_KEY_IDX, 1);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -ENOLINK);
}

static void t_nl_frames(void)
{
	struct nlb b;
	u8 ev[512];
	u8 frame[64];
	struct ieee80211_mgmt *m = (void *)frame;
	struct cfg80211_rx_info info = {};
	u16 ftype = IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION;

	/* register for public action frames (category 4) */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REGISTER_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u16(&b, NL80211_ATTR_FRAME_TYPE, ftype);
	nlb_put(&b, NL80211_ATTR_FRAME_MATCH, "\x04", 1);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(g_d->last_stypes & BIT(IEEE80211_STYPE_ACTION >> 4));
	/* the same match twice */
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EALREADY);
	memset(frame, 0, sizeof(frame));
	m->frame_control = cpu_to_le16(ftype);
	memcpy(m->da, g_d->ndev->dev_addr, ETH_ALEN);
	m->u.action.category = WLAN_CATEGORY_PUBLIC;
	info.freq = MHZ_TO_KHZ(2412);
	info.buf = frame;
	info.len = 30;
	T_ASSERT(cfg80211_rx_mgmt_ext(&g_d->wdev, &info));
	T_EQ(nl_wait_cmd(g_port, NL80211_CMD_FRAME, 500, ev, sizeof(ev)), 0);
	T_EQ(nla_len(gattr((void *)ev, NL80211_ATTR_FRAME)), 30);
	/* another category does not match */
	m->u.action.category = WLAN_CATEGORY_RADIO_MEASUREMENT;
	T_ASSERT(!cfg80211_rx_mgmt_ext(&g_d->wdev, &info));
	/* transmit a public action frame (gets a cookie and a status) */
	m->u.action.category = WLAN_CATEGORY_PUBLIC;
	memcpy(m->sa, g_d->ndev->dev_addr, ETH_ALEN);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_FRAME, frame, 30);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->mgmt_tx, 1);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_FRAME_TX_STATUS, 500, NULL, 0), 0);
	/* a foreign transmitter address is refused */
	m->sa[0] = 0x0a;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_FRAME, frame, 30);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EINVAL);
	/* remain on channel */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REMAIN_ON_CHANNEL);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, 2412);
	nlb_u32(&b, NL80211_ATTR_DURATION, 100);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_REMAIN_ON_CHANNEL, 500, NULL,
			    0), 0);
	/* the registration ends with the socket */
	{
		u32 p2 = hn_open(1);

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REGISTER_FRAME);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
		nlb_u16(&b, NL80211_ATTR_FRAME_TYPE, ftype);
		nlb_put(&b, NL80211_ATTR_FRAME_MATCH, "\x7f", 1);
		T_EQ(nl_req(p2, &b, NULL, NULL), 0);
		hn_close(p2);
		msleep(20);
		m->u.action.category = 0x7f;
		T_ASSERT(!cfg80211_rx_mgmt_ext(&g_d->wdev, &info));
	}
}

static void t_nl_ap(void)
{
	struct nlb b;
	u8 head[64];
	struct ieee80211_mgmt *m = (void *)head;
	u8 rates[] = { 0x82, 0x84 };
	u8 *p;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	memset(head, 0, sizeof(head));
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_BEACON);
	eth_broadcast_addr(m->da);
	memcpy(m->sa, g_d->ndev->dev_addr, ETH_ALEN);
	memcpy(m->bssid, g_d->ndev->dev_addr, ETH_ALEN);
	m->u.beacon.beacon_int = cpu_to_le16(100);
	p = m->u.beacon.variable;
	*p++ = WLAN_EID_SSID;
	*p++ = 4;
	memcpy(p, "apap", 4);
	p += 4;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_START_AP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_BEACON_HEAD, head, (int)(p - head));
	nlb_put(&b, NL80211_ATTR_BEACON_TAIL, "\x01\x02\x82\x84", 4);
	nlb_u32(&b, NL80211_ATTR_BEACON_INTERVAL, 100);
	nlb_u32(&b, NL80211_ATTR_DTIM_PERIOD, 2);
	nlb_put(&b, NL80211_ATTR_SSID, "apap", 4);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, 2412);
	nlb_u32(&b, NL80211_ATTR_CHANNEL_WIDTH, NL80211_CHAN_WIDTH_20_NOHT);
	nlb_u32(&b, NL80211_ATTR_CENTER_FREQ1, 2412);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->aps, 1);
	T_EQ(g_d->wdev.links[0].ap.beacon_interval, 100);
	/* a station of hostapd's */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, "\x02\x00\x00\x00\x00\x99", ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_STA_AID, 1);
	nlb_put(&b, NL80211_ATTR_STA_SUPPORTED_RATES, rates, 2);
	nlb_u16(&b, NL80211_ATTR_STA_LISTEN_INTERVAL, 10);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->stas, 1);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEL_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, "\x02\x00\x00\x00\x00\x99", ETH_ALEN);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->stas, 0);
	/* a beacon without its head is refused */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_BEACON);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_BEACON_HEAD, head, 10);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EINVAL);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_STOP_AP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->aps, 0);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_STATION);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void t_nl_perm(void)
{
	u32 p = hn_open(0);
	struct nlb b;
	struct capa c = {};

	/* reading is for everyone */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_PROTOCOL_FEATURES);
	T_EQ(nl_req(p, &b, capa_cb, &c), 0);
	/* configuring is not */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
	T_EQ(nl_req(p, &b, NULL, NULL), -EPERM);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REQ_SET_REG);
	nlb_put(&b, NL80211_ATTR_REG_ALPHA2, "DE", 3);
	T_EQ(nl_req(p, &b, NULL, NULL), -EPERM);
	hn_close(p);
	/* testmode reaches the driver and its reply comes back */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TESTMODE);
	nlb_u32(&b, NL80211_ATTR_WIPHY, (u32)wiphy_to_rdev(g_d->wiphy)->wiphy_idx);
	nlb_put(&b, NL80211_ATTR_TESTDATA, "ping", 4);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_d->testmode, 1);
}

/* An attribute the policy would accept (mostly): its size, a small or a
 * frequency-like value, nested ones with policy-sized members. */
static bool policy_shaped(struct nlb *b, u16 type, u8 *data)
{
	const struct nla_policy *pt = &nl80211_policy[type];
	static const u32 vals[] = { 0, 1, 2, 3, 4, 6, 7, 11, 14, 36, 100, 2412,
				    2437, 5180, 5955, 0xffffffffu };
	u32 v = vals[trand() % ARRAY_SIZE(vals)];
	u64 v64 = v;

	switch (pt->type) {
	case NLA_U8:
		nlb_u8(b, type, (u8)v);
		return true;
	case NLA_U16:
		nlb_u16(b, type, (u16)v);
		return true;
	case NLA_U32:
	case NLA_S32:
		nlb_u32(b, type, v);
		return true;
	case NLA_U64:
		nlb_put(b, type, &v64, 8);
		return true;
	case NLA_FLAG:
		nlb_flag(b, type);
		return true;
	case NLA_NESTED:
	case NLA_NESTED_ARRAY: {
		struct nlattr *n = nlb_nest(b, type);
		int k = 1 + (int)(trand() % 4);

		for (int j = 0; j < k; j++) {
			u16 st = (u16)(1 + trand() % 16);

			switch (trand() % 4) {
			case 0:
				nlb_u32(b, st, v);
				break;
			case 1:
				nlb_u8(b, st, (u8)v);
				break;
			case 2:
				nlb_put(b, st, data, ETH_ALEN);
				break;
			default:
				nlb_put(b, st, data, (int)(trand() % 40));
			}
		}
		nlb_nest_end(b, n);
		return true;
	}
	default:
		if (pt->len && pt->len <= 96) {
			nlb_put(b, type, data, pt->len);
			return true;
		}
		return false;
	}
}

/* The policy fuzzer: random attributes for every command. */
static void t_nl_fuzz(void)
{
	static struct nlb b;
	u32 p = hn_open(1);
	u32 p_user = hn_open(0);
	int iters = 120000;
	struct capa c = {};

	for (int it = 0; it < iters; it++) {
		u8 cmd = (u8)(1 + trand() % (NL80211_CMD_MAX + 3));
		int nattr = (int)(trand() % 10);
		u32 port = (it % 7) ? p : p_user;

		/* the commands that would change what the rest of the run
		 * relies on */
		if (cmd == NL80211_CMD_DEL_INTERFACE ||
		    cmd == NL80211_CMD_SET_WIPHY_NETNS)
			continue;
		nlb_start(&b, g_nl80211_id, (trand() % 8) ? 0 : NLM_F_DUMP, cmd);
		if (trand() % 4)
			nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_d->ndev->ifindex);
		if (trand() % 4 == 0)
			nlb_u32(&b, NL80211_ATTR_WIPHY,
				(u32)wiphy_to_rdev(g_d->wiphy)->wiphy_idx);
		for (int i = 0; i < nattr; i++) {
			u8 data[96];
			int len = (int)(trand() % sizeof(data));
			u16 type = (u16)(1 + trand() % (NL80211_ATTR_MAX + 4));

			for (int j = 0; j < len; j++)
				data[j] = (u8)trand();
			switch (trand() % 6) {
			case 0: /* a plausible size for the type */
				len = (int)(1u << (trand() % 4));
				break;
			case 2:
			case 3: /* shaped by the policy: past the checks, into
				 * the handlers */
				if (type <= NL80211_ATTR_MAX &&
				    policy_shaped(&b, type, data))
					continue;
				break;
			case 1: { /* nested garbage */
				struct nlattr *n = nlb_nest(&b, type);
				int k = (int)(trand() % 4);

				for (int j = 0; j < k; j++)
					nlb_put(&b, (u16)(trand() % 40), data,
						(int)(trand() % 24));
				nlb_nest_end(&b, n);
				continue;
			}
			default:
				break;
			}
			nlb_put(&b, type, data, len);
		}
		/* truncate now and then */
		if (trand() % 16 == 0 && b.len > NLMSG_HDRLEN + GENL_HDRLEN + 4) {
			u32 cut = b.len - 1 - trand() % 8;

			b.cur->nlmsg_len = cut;
			b.len = cut;
		}
		/* sometimes a broken attribute length */
		if (trand() % 32 == 0 && b.len > NLMSG_HDRLEN + GENL_HDRLEN + 4) {
			struct nlattr *a = (void *)(b.buf + NLMSG_HDRLEN + GENL_HDRLEN);

			a->nla_len = (u16)(trand() % 0xffff);
		}
		T_EQ(hn_send(port, b.buf, b.len), 0);
		hn_drain(port);
		/* a scan started by the fuzzer ends */
		if (g_d->scan_req) {
			struct cfg80211_scan_info info = { .aborted = true };

			cfg80211_scan_done(g_d->scan_req, &info);
			g_d->scan_req = NULL;
		}
		if ((it & 1023) == 0) {
			msleep(1);
			hn_drain(g_events);
		}
	}
	msleep(50);
	hn_drain(g_events);
	hn_close(p);
	hn_close(p_user);
	/* everything still answers */
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_WIPHY);
	nlb_flag(&b, NL80211_ATTR_SPLIT_WIPHY_DUMP);
	T_EQ(nl_req(g_port, &b, capa_cb, &c), 0);
	T_ASSERT(c.bands >= 3);
	kprintf("  nl80211 fuzz: %d requests\n", iters);
}

/* ===========================================================================
 * Group reg
 * ======================================================================== */

static struct ieee80211_channel *chan_of(struct fake_drv *d, int freq)
{
	return ieee80211_get_channel(d->wiphy, freq);
}

static void t_reg_db(void)
{
	struct ieee80211_regdomain *rd;
	const struct ieee80211_reg_rule *r;

	T_EQ(reg_query_regdb_rules("00", &rd), 0);
	T_EQ(rd->alpha2[0], '0');
	T_ASSERT(rd->n_reg_rules >= 5);
	kfree(rd);
	T_EQ(reg_query_regdb_rules("DE", &rd), 0);
	T_EQ(rd->dfs_region, NL80211_DFS_ETSI);
	r = freq_reg_info_regd(MHZ_TO_KHZ(5260), rd, MHZ_TO_KHZ(20));
	T_ASSERT(!IS_ERR(r) && (r->flags & NL80211_RRF_DFS));
	T_ASSERT(r->has_wmm);
	r = freq_reg_info_regd(MHZ_TO_KHZ(5955), rd, MHZ_TO_KHZ(20));
	T_ASSERT(!IS_ERR(r) && (r->flags & NL80211_RRF_NO_OUTDOOR));
	T_EQ(r->power_rule.max_eirp, 2300);
	r = freq_reg_info_regd(MHZ_TO_KHZ(2472), rd, MHZ_TO_KHZ(20));
	T_ASSERT(!IS_ERR(r));
	T_EQ(r->power_rule.max_eirp, 2000);
	kfree(rd);
	T_EQ(reg_query_regdb_rules("US", &rd), 0);
	T_EQ(rd->dfs_region, NL80211_DFS_FCC);
	T_ASSERT(IS_ERR(freq_reg_info_regd(MHZ_TO_KHZ(2472), rd, MHZ_TO_KHZ(20))));
	r = freq_reg_info_regd(MHZ_TO_KHZ(6115), rd, MHZ_TO_KHZ(20));
	T_ASSERT(!IS_ERR(r) && (r->flags & NL80211_RRF_NO_IR));
	kfree(rd);
	T_EQ(reg_query_regdb_rules("JP", &rd), 0);
	r = freq_reg_info_regd(MHZ_TO_KHZ(2484), rd, MHZ_TO_KHZ(20));
	T_ASSERT(!IS_ERR(r) && (r->flags & NL80211_RRF_NO_OFDM));
	kfree(rd);
	T_EQ(reg_query_regdb_rules("XX", &rd), -ENODATA);
}

static void reg_set(u32 port, const char *a2)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REQ_SET_REG);
	nlb_put(&b, NL80211_ATTR_REG_ALPHA2, a2, 3);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	cfg80211_reg_run_pending();
}

static void regget_cb(const struct nlmsghdr *nlh, void *ctx)
{
	char *a2 = ctx;
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_REG_ALPHA2);

	if (a)
		nla_strscpy(a2, a, 3);
}

static void t_reg_apply(void)
{
	struct fake_drv *d = g_d;
	struct nlb b;
	char a2[3] = "";

	/* world: 5 GHz passive, channel 12/13 passive, 14 OFDM-less (beacon
	 * hints of earlier tests are global and stay: channel 149 had none) */
	reg_set(g_port, "00");
	T_ASSERT(chan_of(d, 5745)->flags & IEEE80211_CHAN_NO_IR);
	T_ASSERT(chan_of(d, 2467)->flags & IEEE80211_CHAN_NO_IR);
	T_ASSERT(!(chan_of(d, 2412)->flags & (IEEE80211_CHAN_NO_IR |
					      IEEE80211_CHAN_DISABLED)));
	T_ASSERT(chan_of(d, 5260)->flags & IEEE80211_CHAN_RADAR);
	T_ASSERT(chan_of(d, 5955)->flags & IEEE80211_CHAN_DISABLED);
	/* a beacon on channel 149 lifts NO_IR there */
	cfg80211_put_bss(d->wiphy, inform(d, true,
					  (const u8 *)"\x00\x88\x00\x00\x00\x01",
					  "bh", 149, NULL, 0, -5000));
	cfg80211_reg_run_pending();
	T_ASSERT(!(chan_of(d, 5745)->flags & IEEE80211_CHAN_NO_IR));
	T_ASSERT(chan_of(d, 5745)->beacon_found);
	/* Germany */
	hn_drain(g_events);
	reg_set(g_port, "DE");
	T_EQ(nl_wait_cmd(g_events, NL80211_CMD_REG_CHANGE, 500, NULL, 0), 0);
	T_ASSERT(!(chan_of(d, 2472)->flags & (IEEE80211_CHAN_NO_IR |
					      IEEE80211_CHAN_DISABLED)));
	T_ASSERT(chan_of(d, 2484)->flags & IEEE80211_CHAN_DISABLED);
	T_ASSERT(chan_of(d, 5260)->flags & IEEE80211_CHAN_RADAR);
	T_ASSERT(chan_of(d, 5180)->flags & IEEE80211_CHAN_INDOOR_ONLY);
	T_ASSERT(!(chan_of(d, 5180)->flags & IEEE80211_CHAN_NO_IR));
	T_ASSERT(!(chan_of(d, 5955)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(chan_of(d, 5955)->flags & IEEE80211_CHAN_INDOOR_ONLY);
	T_ASSERT(chan_of(d, 6455)->flags & IEEE80211_CHAN_DISABLED);
	T_EQ(chan_of(d, 2412)->max_power, 20);
	/* channel 1 can go HT40+ but not HT40- */
	T_ASSERT(chan_of(d, 2412)->flags & IEEE80211_CHAN_NO_HT40MINUS);
	T_ASSERT(!(chan_of(d, 2412)->flags & IEEE80211_CHAN_NO_HT40PLUS));
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_REG);
	T_EQ(nl_req(g_port, &b, regget_cb, a2), 0);
	T_ASSERT(!strcmp(a2, "DE"));
	/* the United States */
	reg_set(g_port, "US");
	T_ASSERT(chan_of(d, 2467)->flags & IEEE80211_CHAN_DISABLED);
	T_ASSERT(!(chan_of(d, 2462)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(chan_of(d, 5955)->flags & IEEE80211_CHAN_NO_IR);
	T_ASSERT(chan_of(d, 5745)->flags != IEEE80211_CHAN_DISABLED);
	/* Japan: channel 14, no OFDM */
	reg_set(g_port, "JP");
	T_ASSERT(!(chan_of(d, 2484)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(chan_of(d, 2484)->flags & IEEE80211_CHAN_NO_OFDM);
	/* an unknown country is refused */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REQ_SET_REG);
	nlb_put(&b, NL80211_ATTR_REG_ALPHA2, "QQ", 3);
	T_EQ(nl_req(g_port, &b, NULL, NULL), -EINVAL);
	/* the dump: the global domain */
	a2[0] = 0;
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_REG);
	T_EQ(nl_req(g_port, &b, regget_cb, a2), 0);
	T_ASSERT(!strcmp(a2, "JP"));
	reg_set(g_port, "00");
}

/* iwlwifi's order: the firmware's domain arrives during the INIT firmware
 * run, before the wiphy is registered (iwl_mvm_init_mcc ->
 * regulatory_set_wiphy_regd_sync, rtnl + wiphy lock held) */
static void reg_sm_pre_register(struct wiphy *wiphy)
{
	struct ieee80211_regdomain *rd;

	T_EQ(reg_query_regdb_rules("DE", &rd), 0);
	rtnl_lock();
	wiphy_lock(wiphy);
	T_EQ(regulatory_set_wiphy_regd_sync(wiphy, rd), 0);
	wiphy_unlock(wiphy);
	rtnl_unlock();
	kfree(rd);
}

static void t_reg_self_managed(void)
{
	struct fake_drv *d;
	struct ieee80211_regdomain *rd;

	/* Registration keeps what the firmware's domain set before it (the
	 * channels are not disabled wholesale), and marks the wiphy as one
	 * that ignores beacon hints and country elements.  A self-managed
	 * wiphy may disable beacon hints itself (mt7921/mt7925). */
	g_pre_register = reg_sm_pre_register;
	d = fake_create(false, REGULATORY_WIPHY_SELF_MANAGED |
			       REGULATORY_DISABLE_BEACON_HINTS, 0x20);
	g_pre_register = NULL;
	T_ASSERT(!(chan_of(d, 2412)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(!(chan_of(d, 2472)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(!(chan_of(d, 5180)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(d->wiphy->regulatory_flags & REGULATORY_DISABLE_BEACON_HINTS);
	T_ASSERT(d->wiphy->regulatory_flags & REGULATORY_COUNTRY_IE_IGNORE);
	T_EQ(reg_query_regdb_rules("DE", &rd), 0);
	rtnl_lock();
	wiphy_lock(d->wiphy);
	T_EQ(regulatory_set_wiphy_regd_sync(d->wiphy, rd), 0);
	wiphy_unlock(d->wiphy);
	rtnl_unlock();
	kfree(rd);
	T_ASSERT(!(chan_of(d, 2412)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(chan_of(d, 5260)->flags & IEEE80211_CHAN_RADAR);
	/* a user's country does not change it */
	reg_set(g_port, "US");
	T_ASSERT(!(chan_of(d, 2472)->flags & IEEE80211_CHAN_DISABLED));
	reg_set(g_port, "00");
	/* The firmware's form (iwlwifi, iwl_parse_nvm_mcc_info): world code
	 * "00", one rule per channel, AUTO_BW with a maximum bandwidth of 0
	 * -- the width comes from the adjacent rules. */
	rd = kzalloc(struct_size(rd, reg_rules, 3), GFP_KERNEL);
	T_ASSERT(rd);
	rd->n_reg_rules = 3;
	rd->alpha2[0] = '0';
	rd->alpha2[1] = '0';
	for (int i = 0; i < 3; i++) {
		struct ieee80211_reg_rule *r = &rd->reg_rules[i];
		u32 c = 5180 + 20 * (u32)i;

		r->freq_range.start_freq_khz = MHZ_TO_KHZ(c - 10);
		r->freq_range.end_freq_khz = MHZ_TO_KHZ(c + 10);
		r->freq_range.max_bandwidth_khz = 0;
		r->power_rule.max_eirp = DBM_TO_MBM(22);
		r->flags = NL80211_RRF_AUTO_BW;
	}
	rtnl_lock();
	wiphy_lock(d->wiphy);
	T_EQ(regulatory_set_wiphy_regd_sync(d->wiphy, rd), 0);
	wiphy_unlock(d->wiphy);
	rtnl_unlock();
	kfree(rd);
	T_ASSERT(!(chan_of(d, 5200)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(chan_of(d, 2412)->flags & IEEE80211_CHAN_DISABLED);
	fake_destroy(d);
}

/* A driver's own domain (rtlwifi/ath/brcmfmac form): channels 1-11 only,
 * 2402-2472 MHz.  Channel 12 (2467 MHz) fits there with 10 MHz but not
 * with 20 MHz: it stays off. */
static void reg_custom_pre_register(struct wiphy *wiphy)
{
	struct ieee80211_regdomain *rd;

	rd = kzalloc(struct_size(rd, reg_rules, 2), GFP_KERNEL);
	T_ASSERT(rd);
	rd->n_reg_rules = 2;
	rd->alpha2[0] = '9';
	rd->alpha2[1] = '9';
	rd->reg_rules[0].freq_range.start_freq_khz = MHZ_TO_KHZ(2402);
	rd->reg_rules[0].freq_range.end_freq_khz = MHZ_TO_KHZ(2472);
	rd->reg_rules[0].freq_range.max_bandwidth_khz = MHZ_TO_KHZ(40);
	rd->reg_rules[0].power_rule.max_eirp = DBM_TO_MBM(20);
	rd->reg_rules[1].freq_range.start_freq_khz = MHZ_TO_KHZ(5170);
	rd->reg_rules[1].freq_range.end_freq_khz = MHZ_TO_KHZ(5250);
	rd->reg_rules[1].freq_range.max_bandwidth_khz = MHZ_TO_KHZ(80);
	rd->reg_rules[1].power_rule.max_eirp = DBM_TO_MBM(20);
	wiphy_apply_custom_regulatory(wiphy, rd);
	kfree(rd);
}

static void t_reg_custom(void)
{
	struct fake_drv *d;

	g_pre_register = reg_custom_pre_register;
	d = fake_create(false, REGULATORY_CUSTOM_REG, 0x21);
	g_pre_register = NULL;
	T_ASSERT(!(chan_of(d, 2412)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(!(chan_of(d, 2462)->flags & IEEE80211_CHAN_DISABLED));
	T_ASSERT(chan_of(d, 2467)->flags & IEEE80211_CHAN_DISABLED);
	T_ASSERT(chan_of(d, 2472)->flags & IEEE80211_CHAN_DISABLED);
	T_ASSERT(!(chan_of(d, 5180)->flags & IEEE80211_CHAN_DISABLED));
	fake_destroy(d);
}

/* ---- enforcement after a change of domain ---- */

/* the grace period ends now; the wiphys' checks run */
static void reg_enforce_now(struct fake_drv *d)
{
	cfg80211_reg_check_expire();
	T_ASSERT(!cfg80211_reg_check_pending());
	wiphy_lock(d->wiphy);
	wiphy_work_flush(d->wiphy, NULL);
	wiphy_unlock(d->wiphy);
}

/* a domain change and its enforcement settled before a test starts */
static void reg_settle(struct fake_drv *d, const char *a2)
{
	reg_set(g_port, a2);
	reg_enforce_now(d);
}

static void ap_start(struct fake_drv *d, u32 freq)
{
	struct nlb b;
	u8 head[64];
	struct ieee80211_mgmt *m = (void *)head;
	u8 *p;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	memset(head, 0, sizeof(head));
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_BEACON);
	eth_broadcast_addr(m->da);
	memcpy(m->sa, d->ndev->dev_addr, ETH_ALEN);
	memcpy(m->bssid, d->ndev->dev_addr, ETH_ALEN);
	m->u.beacon.beacon_int = cpu_to_le16(100);
	p = m->u.beacon.variable;
	*p++ = WLAN_EID_SSID;
	*p++ = 4;
	memcpy(p, "regp", 4);
	p += 4;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_START_AP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)d->ndev->ifindex);
	nlb_put(&b, NL80211_ATTR_BEACON_HEAD, head, (int)(p - head));
	nlb_put(&b, NL80211_ATTR_BEACON_TAIL, "\x01\x02\x82\x84", 4);
	nlb_u32(&b, NL80211_ATTR_BEACON_INTERVAL, 100);
	nlb_u32(&b, NL80211_ATTR_DTIM_PERIOD, 2);
	nlb_put(&b, NL80211_ATTR_SSID, "regp", 4);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, freq);
	nlb_u32(&b, NL80211_ATTR_CHANNEL_WIDTH, NL80211_CHAN_WIDTH_20_NOHT);
	nlb_u32(&b, NL80211_ATTR_CENTER_FREQ1, freq);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(d->aps, 1);
	T_EQ(d->wdev.links[0].ap.beacon_interval, 100);
}

static void ap_end(struct fake_drv *d)
{
	struct nlb b;

	if (d->aps) {
		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_STOP_AP);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)d->ndev->ifindex);
		T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	}
	T_EQ(d->aps, 0);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)d->ndev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_STATION);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void sta_connect(struct fake_drv *d, int chan, u8 last)
{
	u8 ap[ETH_ALEN] = { 0x00, 0x66, 0x66, 0x66, 0x66, last };
	struct cfg80211_connect_params cp = {};
	int err;

	cfg80211_put_bss(d->wiphy, inform(d, false, ap, "regnet", chan, NULL,
					  0, -4000));
	cp.ssid = (const u8 *)"regnet";
	cp.ssid_len = 6;
	cp.privacy = true;
	cp.auth_type = NL80211_AUTHTYPE_AUTOMATIC;
	cp.bssid = ap;
	wiphy_lock(d->wiphy);
	err = cfg80211_connect(wiphy_to_rdev(d->wiphy), d->ndev, &cp, NULL, NULL);
	wiphy_unlock(d->wiphy);
	T_EQ(err, 0);
	T_EQ(wait_connected(&d->wdev, 2000), 0);
}

static void sta_disconnect(struct fake_drv *d)
{
	wiphy_lock(d->wiphy);
	if (d->wdev.connected)
		T_EQ(cfg80211_disconnect(wiphy_to_rdev(d->wiphy), d->ndev,
					 WLAN_REASON_DEAUTH_LEAVING, true), 0);
	wiphy_unlock(d->wiphy);
	T_ASSERT(!d->wdev.connected);
}

static void t_reg_enforce(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x22);
	int deauths;

	fake_up(d);

	/* An access point on channel 13 (Germany allows it, the United
	 * States do not).  The change does nothing for the grace period;
	 * then the access point stops. */
	reg_settle(d, "DE");
	ap_start(d, 2472);
	reg_set(g_port, "US");
	T_ASSERT(chan_of(d, 2472)->flags & IEEE80211_CHAN_DISABLED);
	T_ASSERT(cfg80211_reg_check_pending());
	msleep(100);
	wiphy_lock(d->wiphy);
	wiphy_work_flush(d->wiphy, NULL);
	wiphy_unlock(d->wiphy);
	T_EQ(d->aps, 1);
	T_EQ(d->wdev.links[0].ap.beacon_interval, 100);
	reg_enforce_now(d);
	T_EQ(d->aps, 0);
	T_EQ(d->wdev.links[0].ap.beacon_interval, 0);
	ap_end(d);

	/* one on channel 1: allowed in both, it stays */
	ap_start(d, 2412);
	reg_set(g_port, "DE");
	T_ASSERT(cfg80211_reg_check_pending());
	reg_enforce_now(d);
	T_EQ(d->aps, 1);
	ap_end(d);

	/* every new change restarts the grace period: two changes, one
	 * enforcement with the domain in effect at its end */
	reg_settle(d, "DE");
	ap_start(d, 2472);
	reg_set(g_port, "US");
	reg_set(g_port, "DE");
	T_ASSERT(cfg80211_reg_check_pending());
	reg_enforce_now(d);
	T_EQ(d->aps, 1);
	ap_end(d);

	/* A station connected on channel 13: disconnected after the grace
	 * period once the channel is disabled. */
	reg_settle(d, "DE");
	deauths = d->deauths;
	sta_connect(d, 13, 0x13);
	reg_set(g_port, "US");
	T_ASSERT(cfg80211_reg_check_pending());
	T_ASSERT(d->wdev.connected);
	reg_enforce_now(d);
	T_ASSERT(!d->wdev.connected);
	T_EQ(d->deauths, deauths + 1);
	T_ASSERT(!d->wdev.links[0].client.current_bss);

	/* one on channel 9 (20 MHz as far as the core knows): stays */
	reg_settle(d, "DE");
	deauths = d->deauths;
	sta_connect(d, 9, 0x09);
	reg_set(g_port, "US");
	reg_enforce_now(d);
	T_ASSERT(d->wdev.connected);
	T_EQ(d->deauths, deauths);
	sta_disconnect(d);

	/* The same with the driver reporting 40 MHz (channels 9 + 13): the
	 * connection's channel definition counts, it is disconnected. */
	reg_settle(d, "DE");
	deauths = d->deauths;
	sta_connect(d, 9, 0x29);
	cfg80211_chandef_create(&g_getchan, chan_of(d, 2452),
				NL80211_CHAN_HT40PLUS);
	wiphy_lock(d->wiphy);
	T_ASSERT(cfg80211_chandef_usable(d->wiphy, &g_getchan,
					 IEEE80211_CHAN_DISABLED));
	wiphy_unlock(d->wiphy);
	reg_set(g_port, "US");
	T_ASSERT(d->wdev.connected);
	reg_enforce_now(d);
	memset(&g_getchan, 0, sizeof(g_getchan));
	T_ASSERT(!d->wdev.connected);
	T_EQ(d->deauths, deauths + 1);

	/* An interface that is down has nothing to enforce. */
	reg_settle(d, "DE");
	ap_start(d, 2472);
	rtnl_lock();
	(void)dev_change_flags(d->ndev, 0);
	rtnl_unlock();
	T_EQ(d->aps, 0);
	reg_set(g_port, "US");
	reg_enforce_now(d);
	fake_up(d);
	ap_end(d);

	/* The indoor setting cleared: the channels are checked again. */
	reg_settle(d, "00");
	rtnl_lock();
	T_EQ(regulatory_hint_indoor(true, 0), 0);
	rtnl_unlock();
	T_ASSERT(!cfg80211_reg_check_pending());
	rtnl_lock();
	T_EQ(regulatory_hint_indoor(false, 0), 0);
	rtnl_unlock();
	T_ASSERT(cfg80211_reg_check_pending());
	reg_enforce_now(d);
	fake_destroy(d);
}

/* A wiphy unregistered while the enforcement waits, or after its check
 * was queued, is never touched again (the sanitizer sees any access). */
static void t_reg_enforce_unregister(void)
{
	struct fake_drv *d = fake_create(false, 0, 0x23);

	fake_up(d);
	reg_settle(d, "DE");
	ap_start(d, 2472);
	reg_set(g_port, "US");
	T_ASSERT(cfg80211_reg_check_pending());
	fake_destroy(d);
	cfg80211_reg_check_expire();

	d = fake_create(false, 0, 0x24);
	fake_up(d);
	reg_settle(d, "DE");
	ap_start(d, 2472);
	reg_set(g_port, "US");
	/* the checks are queued as the wiphys' works, then it goes */
	cfg80211_reg_check_expire();
	fake_destroy(d);
	msleep(50);
	reg_settle(g_d, "00");
}

/* iwlwifi's form: the firmware's domain from inside the driver, rtnl and
 * the wiphy lock held; the check waits for the grace period too. */
static void t_reg_enforce_self_managed(void)
{
	struct fake_drv *d;
	struct ieee80211_regdomain *rd;

	g_pre_register = reg_sm_pre_register;
	d = fake_create(false, REGULATORY_WIPHY_SELF_MANAGED, 0x25);
	g_pre_register = NULL;
	fake_up(d);
	reg_enforce_now(d);
	ap_start(d, 2472); /* DE: channel 13 allowed */
	/* the United States: channel 13 off */
	T_EQ(reg_query_regdb_rules("US", &rd), 0);
	rtnl_lock();
	wiphy_lock(d->wiphy);
	T_EQ(regulatory_set_wiphy_regd_sync(d->wiphy, rd), 0);
	wiphy_unlock(d->wiphy);
	rtnl_unlock();
	T_ASSERT(chan_of(d, 2472)->flags & IEEE80211_CHAN_DISABLED);
	T_ASSERT(cfg80211_reg_check_pending());
	T_EQ(d->aps, 1);
	reg_enforce_now(d);
	T_EQ(d->aps, 0);
	ap_end(d);
	/* the deferred form (regulatory_set_wiphy_regd, from any context) */
	T_EQ(regulatory_set_wiphy_regd(d->wiphy, rd), 0);
	kfree(rd);
	cfg80211_reg_run_pending();
	T_ASSERT(cfg80211_reg_check_pending());
	reg_enforce_now(d);
	fake_destroy(d);
}

/* The relaxed NO_IR rules: a GO (not an AP) may beacon on an
 * IR_CONCURRENT channel while a station of the same device is connected
 * in the same UNII band; on an indoor-only one while indoors. */
static void t_reg_relax(void)
{
	struct fake_drv *d = fake_create(false, REGULATORY_ENABLE_RELAX_NO_IR,
					 0x26);
	struct ieee80211_channel *c149 = chan_of(d, 5745);
	struct ieee80211_channel *c165 = chan_of(d, 5825);
	struct cfg80211_chan_def cd;

	fake_up(d);
	reg_settle(d, "00");
	wiphy_lock(d->wiphy);
	c149->flags |= IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_IR_CONCURRENT;
	c165->flags |= IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_IR_CONCURRENT;
	cfg80211_chandef_create(&cd, c149, NL80211_CHAN_NO_HT);
	T_ASSERT(!cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
						NL80211_IFTYPE_P2P_GO));
	wiphy_unlock(d->wiphy);
	sta_connect(d, 153, 0x53);
	wiphy_lock(d->wiphy);
	/* same UNII band as the station's AP: the GO may */
	T_ASSERT(cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
					       NL80211_IFTYPE_P2P_GO));
	/* an AP never; nor without asking for the relaxation */
	T_ASSERT(!cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
						NL80211_IFTYPE_AP));
	T_ASSERT(!cfg80211_reg_can_beacon(d->wiphy, &cd,
					  NL80211_IFTYPE_P2P_GO));
	/* channel 165 is its own bundle */
	cfg80211_chandef_create(&cd, c165, NL80211_CHAN_NO_HT);
	T_ASSERT(!cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
						NL80211_IFTYPE_P2P_GO));
	d->wiphy->regulatory_flags &= ~REGULATORY_ENABLE_RELAX_NO_IR;
	cfg80211_chandef_create(&cd, c149, NL80211_CHAN_NO_HT);
	T_ASSERT(!cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
						NL80211_IFTYPE_P2P_GO));
	d->wiphy->regulatory_flags |= REGULATORY_ENABLE_RELAX_NO_IR;
	wiphy_unlock(d->wiphy);
	sta_disconnect(d);
	/* indoor-only: while indoors */
	wiphy_lock(d->wiphy);
	c149->flags &= ~IEEE80211_CHAN_IR_CONCURRENT;
	c149->flags |= IEEE80211_CHAN_INDOOR_ONLY;
	T_ASSERT(!cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
						NL80211_IFTYPE_P2P_GO));
	wiphy_unlock(d->wiphy);
	rtnl_lock();
	T_EQ(regulatory_hint_indoor(true, 0), 0);
	rtnl_unlock();
	wiphy_lock(d->wiphy);
	T_ASSERT(cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
					       NL80211_IFTYPE_P2P_GO));
	wiphy_unlock(d->wiphy);
	rtnl_lock();
	T_EQ(regulatory_hint_indoor(false, 0), 0);
	rtnl_unlock();
	wiphy_lock(d->wiphy);
	T_ASSERT(!cfg80211_reg_can_beacon_relax(d->wiphy, &cd,
						NL80211_IFTYPE_P2P_GO));
	wiphy_unlock(d->wiphy);
	reg_enforce_now(d);
	fake_destroy(d);
	reg_settle(g_d, "00");
}

/* regulatory_hint() takes whatever the hardware carries (rtw88/rtw89
 * EFUSE codes may be 0xff bytes or digits): the wiphy leaves its own
 * custom domain at once, a code the database does not know is dropped
 * later and the global domain stays in effect. */
static void t_reg_driver_hint(void)
{
	static const char *const bad[] = { "\xff\xff", "12", "\x00\x00", "Q1" };
	struct regulatory_request lr, now;
	struct fake_drv *d;
	const struct ieee80211_regdomain *rd;

	for (size_t i = 0; i < ARRAY_SIZE(bad); i++) {
		g_pre_register = reg_custom_pre_register;
		d = fake_create(false, REGULATORY_CUSTOM_REG, 0x27);
		g_pre_register = NULL;
		reg_get_last_request(&lr);
		hn_drain(g_events);
		T_EQ(regulatory_hint(d->wiphy, bad[i]), 0);
		T_ASSERT(!(d->wiphy->regulatory_flags & REGULATORY_CUSTOM_REG));
		cfg80211_reg_run_pending();
		reg_get_last_request(&now);
		T_EQ(now.alpha2[0], lr.alpha2[0]);
		T_EQ(now.alpha2[1], lr.alpha2[1]);
		T_EQ(now.initiator, lr.initiator);
		T_EQ(nl_wait_cmd(g_events, NL80211_CMD_REG_CHANGE, 50, NULL, 0),
		     -ETIME);
		/* the global domain applies to it from now on */
		reg_set(g_port, "US");
		T_EQ(chan_of(d, 2412)->max_reg_power, 30);
		T_EQ(chan_of(d, 5180)->max_reg_power, 23);
		reg_set(g_port, "00");
		fake_destroy(d);
	}
	/* a known code in lower case: the wiphy gets that country */
	g_pre_register = reg_custom_pre_register;
	d = fake_create(false, REGULATORY_CUSTOM_REG, 0x28);
	g_pre_register = NULL;
	T_EQ(regulatory_hint(d->wiphy, "de"), 0);
	cfg80211_reg_run_pending();
	rcu_read_lock();
	rd = get_wiphy_regdom(d->wiphy);
	T_ASSERT(rd && rd->alpha2[0] == 'D' && rd->alpha2[1] == 'E');
	rcu_read_unlock();
	fake_destroy(d);
	reg_settle(g_d, "00");
}

/* ===========================================================================
 * Group rfkill
 * ======================================================================== */

#define RFKILL_IOCTL_MAX_SIZE_ (((1U) << 30) | (4u << 16) | ('R' << 8) | 2)

static void t_rfkill(void)
{
	struct vfs_file *f = hn_dev_open("/dev/rfkill");
	struct rfkill_ev ev;
	struct fake_drv *d;
	u32 size = 9, idx;
	long n;

	T_ASSERT(f);
	T_EQ(sizeof(struct rfkill_ev), 9);
	/* the switches of earlier tests are gone: nothing to read */
	T_EQ(hn_dev_read(f, &ev, sizeof(ev), 1), -EAGAIN);
	T_ASSERT(!(hn_dev_poll(f, 1) & 1));
	d = fake_create(false, 0, 0x30);
	fake_up(d);
	/* the old size by default */
	n = hn_dev_read(f, &ev, sizeof(ev), 1);
	T_EQ(n, 8);
	T_EQ(ev.op, RFKILL_EV_OP_ADD);
	T_EQ(ev.type, RFKILL_TYPE_WLAN);
	T_EQ(ev.soft, 0);
	idx = ev.idx;
	T_EQ(hn_dev_ioctl(f, RFKILL_IOCTL_MAX_SIZE_, &size), 0);
	/* airplane mode: every WLAN switch blocked */
	memset(&ev, 0, sizeof(ev));
	ev.op = RFKILL_EV_OP_CHANGE_ALL;
	ev.type = RFKILL_TYPE_WLAN;
	ev.soft = 1;
	T_EQ(hn_dev_write(f, &ev, 8), 8);
	T_ASSERT(rfkill_blocked(d->wiphy->rfkill));
	T_ASSERT(!(d->ndev->flags & IFF_UP));
	n = hn_dev_read(f, &ev, sizeof(ev), 1);
	T_EQ(n, 9);
	T_EQ(ev.op, RFKILL_EV_OP_CHANGE);
	T_EQ(ev.soft, 1);
	/* blocked: the interface stays down */
	rtnl_lock();
	T_EQ(dev_change_flags(d->ndev, IFF_UP), -ERFKILL);
	rtnl_unlock();
	/* one switch unblocked: the type's default stays blocked */
	ev.op = RFKILL_EV_OP_CHANGE;
	ev.idx = idx;
	ev.soft = 0;
	T_EQ(hn_dev_write(f, &ev, 8), 8);
	T_ASSERT(!rfkill_blocked(d->wiphy->rfkill));
	(void)hn_dev_read(f, &ev, sizeof(ev), 1);
	/* every one (and the default for new switches) */
	memset(&ev, 0, sizeof(ev));
	ev.op = RFKILL_EV_OP_CHANGE_ALL;
	ev.type = RFKILL_TYPE_WLAN;
	ev.soft = 0;
	T_EQ(hn_dev_write(f, &ev, 8), 8);
	T_ASSERT(!rfkill_blocked(d->wiphy->rfkill));
	(void)hn_dev_read(f, &ev, sizeof(ev), 1);
	/* the hardware switch */
	wiphy_rfkill_set_hw_state(d->wiphy, true);
	for (int i = 0; i < 500 && !(hn_dev_poll(f, 1) & 1); i++)
		msleep(2);
	n = hn_dev_read(f, &ev, sizeof(ev), 1);
	T_EQ(n, 9);
	T_EQ(ev.hard, 1);
	T_EQ(ev.hard_block_reasons, RFKILL_HARD_BLOCK_SIGNAL);
	wiphy_rfkill_set_hw_state(d->wiphy, false);
	msleep(20);
	(void)hn_dev_read(f, &ev, sizeof(ev), 1);
	/* bad writes */
	T_EQ(hn_dev_write(f, &ev, 4), -EINVAL);
	ev.op = 9;
	T_EQ(hn_dev_write(f, &ev, 8), -EINVAL);
	ev.op = RFKILL_EV_OP_CHANGE;
	ev.type = 200;
	T_EQ(hn_dev_write(f, &ev, 8), -EINVAL);
	/* a second reader sees the switch at once */
	{
		struct vfs_file *g = hn_dev_open("/dev/rfkill");

		T_EQ(hn_dev_read(g, &ev, sizeof(ev), 1), 8);
		T_EQ(ev.op, RFKILL_EV_OP_ADD);
		hn_dev_close(g);
	}
	fake_destroy(d);
	n = hn_dev_read(f, &ev, sizeof(ev), 1);
	while (n > 0 && ev.op != RFKILL_EV_OP_DEL)
		n = hn_dev_read(f, &ev, sizeof(ev), 1);
	T_EQ(ev.op, RFKILL_EV_OP_DEL);
	T_EQ(hn_dev_read(f, &ev, sizeof(ev), 1), -EAGAIN);
	hn_dev_close(f);
}


/* What /sys shows (wl_sysfs.h): the wiphy by index, name and interface,
 * its switch and the wiphy the switch belongs to, a block through it,
 * nothing left once the device is gone. */
static void t_sysfs_core(void)
{
	struct wl_sysfs_wiphy w;
	struct wl_sysfs_rfkill r;
	struct fake_drv *d = fake_create(false, 0, 0x31);
	char phy[WL_SYSFS_NAME], name[16];
	int idx, found = 0;

	fake_up(d);
	idx = get_wiphy_idx(d->wiphy);
	T_EQ(wl_sysfs_wiphy_by_idx(idx, &w), 0);
	T_EQ(w.idx, idx);
	T_ASSERT(!strcmp(w.name, wiphy_name(d->wiphy)));
	T_ASSERT(!memcmp(w.perm_addr, d->wiphy->perm_addr, ETH_ALEN));
	T_ASSERT(w.pci == NULL); /* the fake sits on no PCI function */
	snprintf(name, sizeof(name), "%s", w.name);
	memset(&w, 0, sizeof(w));
	T_EQ(wl_sysfs_wiphy_by_name(name, &w), 0);
	T_EQ(w.idx, idx);
	T_EQ(wl_sysfs_wiphy_by_name("nophy", &w), -ENOENT);
	T_EQ(wl_sysfs_wiphy_next(idx - 1, &w), 0);
	T_EQ(w.idx, idx);
	T_EQ(wl_sysfs_wiphy_next(idx, &w), -ENOENT);
	T_EQ(wl_sysfs_netdev_wiphy(d->ndev->ifindex, &w), 0);
	T_EQ(w.idx, idx);
	T_EQ(wl_sysfs_netdev_wiphy(9999, &w), -ENOENT);
	/* the switch: its wiphy is the one the interface leads to */
	for (u32 from = 0; !wl_sysfs_rfkill_next(from, &r); from = r.idx + 1) {
		if (wl_sysfs_wiphy_of_device(r.parent, phy, sizeof(phy)) ||
		    strcmp(phy, name))
			continue;
		found = 1;
		T_EQ(r.type, RFKILL_TYPE_WLAN);
		T_EQ(r.soft, 0);
		T_EQ(r.hard, 0);
		T_EQ(wl_sysfs_rfkill_set_soft(r.idx, 1), 0);
		T_ASSERT(rfkill_blocked(d->wiphy->rfkill));
		T_EQ(wl_sysfs_rfkill_by_idx(r.idx, &r), 0);
		T_EQ(r.soft, 1);
		T_EQ(wl_sysfs_rfkill_set_soft(r.idx, 0), 0);
		T_ASSERT(!rfkill_blocked(d->wiphy->rfkill));
		break;
	}
	T_ASSERT(found);
	T_EQ(wl_sysfs_rfkill_set_soft(0x7fffffff, 1), -ENOENT);
	{
		u32 ridx = r.idx;

		fake_destroy(d);
		T_EQ(wl_sysfs_wiphy_by_idx(idx, &w), -ENOENT);
		T_EQ(wl_sysfs_rfkill_by_idx(ridx, &r), -ENOENT);
	}
}

/* ===========================================================================
 * Main
 * ======================================================================== */

static int want(const char *group)
{
	if (g_argc < 2)
		return 1;
	for (int i = 1; i < g_argc; i++)
		if (!strcmp(g_argv[i], group) || !strcmp(g_argv[i], "all"))
			return 1;
	return 0;
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	g_argc = argc;
	g_argv = argv;
	kshim_init_main();
	h_set_sim_cpu(0);
	workqueue_init();
	T_EQ(wl_alloc_init(), 0);
	T_EQ(wl_sched_init(), 0);
	T_EQ(wl_rcu_init(), 0);
	skb_pool_init();
	genl_init();
	T_EQ(wl_init_cfg80211(), 0);
	if (want("rfkill")) {
		test_case("rfkill", t_rfkill);
		test_case("sysfs_core", t_sysfs_core);
	}
	/* first: the beacon hints of the BSS table tests are global and
	 * would lift the world domain's passive flags the reg group checks */
	if (want("nl80211") || want("reg")) {
		g_d = fake_create(false, 0, 0x01);
		fake_up(g_d);
		g_port = hn_open(1);
		g_events = hn_open(1);
		test_case("nl_features", t_nl_features);
		hn_join(g_events, g_grp_config);
		hn_join(g_events, g_grp_scan);
		hn_join(g_events, g_grp_mlme);
		hn_join(g_events, g_grp_reg);
		if (want("nl80211")) {
			test_case("nl_wiphy_dump", t_nl_wiphy_dump);
			test_case("nl_interface", t_nl_interface);
			test_case("nl_scan", t_nl_scan);
			test_case("nl_scan_split", t_nl_scan_split);
			test_case("nl_connect_wpa", t_nl_connect_wpa);
			test_case("nl_frames", t_nl_frames);
			test_case("nl_ap", t_nl_ap);
			test_case("nl_perm", t_nl_perm);
			test_case("nl_fuzz", t_nl_fuzz);
		}
		if (want("reg")) {
			test_case("reg_db", t_reg_db);
			test_case("reg_apply", t_reg_apply);
			test_case("reg_self_managed", t_reg_self_managed);
			test_case("reg_custom", t_reg_custom);
			test_case("reg_enforce", t_reg_enforce);
			test_case("reg_enforce_unregister",
				  t_reg_enforce_unregister);
			test_case("reg_enforce_self_managed",
				  t_reg_enforce_self_managed);
			test_case("reg_relax", t_reg_relax);
			test_case("reg_driver_hint", t_reg_driver_hint);
		}
		hn_close(g_port);
		hn_close(g_events);
		fake_destroy(g_d);
	}
	if (want("cfg80211")) {
		test_case("register", t_register);
		test_case("util", t_util);
		test_case("bss_table", t_bss_table);
		test_case("hidden_ssid", t_hidden_ssid);
		test_case("mbssid", t_mbssid);
		test_case("ie_fuzz", t_ie_fuzz);
		test_case("sme_softmac", t_sme_softmac);
		test_case("sme_fullmac", t_sme_fullmac);
	}
	test_summary_and_exit();
	return 0;
}

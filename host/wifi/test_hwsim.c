/* Host tests of the simulated radio driver (mac80211_hwsim) end to end
 * (host/test-wifi.sh hwsim): two hwsim radios on one simulated air over
 * the real net80211, wireless core (cfg80211/nl80211), generic netlink,
 * skb and cipher code.  Radio 0 is driven through nl80211 the way hostapd
 * does it (SET_INTERFACE AP, frame registrations, START_AP, the
 * authentication/association answers through FRAME, NEW/SET/DEL_STATION,
 * EAPOL over the control port, NEW_KEY, SET_STATION authorized), radio 1
 * the way wpa_supplicant does it (TRIGGER_SCAN, AUTHENTICATE, ASSOCIATE,
 * EAPOL over the control port, NEW_KEY, SET_STATION authorized).
 *
 * Groups (all by default; names after "--" pick):
 *   hwsim-e2e    radios at boot (wifi.hwsim=2), AP start with beacons on
 *                the air, scan, WPA2-style association with a scripted
 *                4-way handshake (keys on both sides, CCMP "hardware"
 *                keys of hwsim with software encryption), data both
 *                ways, group frames, frames between two stations,
 *                client power save (stack-driven: PM null frames, TIM,
 *                PS-Poll, dynamic wake-up) with frames held by the AP,
 *                group frames held for the DTIM, U-APSD service period,
 *                TX fragmentation, TX A-MPDU session over the air,
 *                PROBE_CLIENT, deauthentication, AP stop
 *   hwsim-fuzz   TIM encoder/parser property test, AP-side reception of
 *                random management/control/data frames (100k+), random
 *                beacons to the client
 *   hwsim-paged  (named explicitly) every frame received in a page
 *                fragment with an empty linear part (hwsim's paged_rx),
 *                for the groups run with it
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "hwsimtest"
#include "kernel/net/net80211/ieee80211_i.h"
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/nl80211_int.h"
#include "hnet.h"

void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
int wl_init_net80211(void);
int wl_init_init_mac80211_hwsim(void);
static int g_argc;
static char **g_argv;

static u32 g_seed = 4242;
static u32 trand(void)
{
	g_seed = g_seed * 1103515245u + 12345u;
	return g_seed >> 8;
}

/* the boot command line hwsim reads */
const char *storage_boot_cmdline(void);
const char *storage_boot_cmdline(void)
{
	return "root=x wifi.hwsim=2 quiet";
}

/* the PCI unbind of the compat layer (wl_pci.c): no PCI devices here */
void device_release_driver(struct device *dev)
{
	(void)dev;
}

/* ===========================================================================
 * The network core's side
 * ======================================================================== */

static struct sk_buff_head g_rx_a, g_rx_b; /* delivered to the AP / client */
static struct sk_buff_head g_rx_v; /* delivered to the AP's VLANs */
volatile int packet_sockets_active;
static net_device_t *g_dev_a, *g_dev_b;

void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype)
{
	(void)skb;
	(void)ethertype;
}

static u64 g_rx_nonlinear; /* frames delivered in pieces (hwsim-paged) */

int netif_receive_skb(sk_buff_t *skb)
{
	struct sk_buff_head *q = skb->dev == g_dev_a ? &g_rx_a :
				 skb->dev == g_dev_b ? &g_rx_b : &g_rx_v;

	/* the checks read the frames in one piece */
	if (skb_is_nonlinear(skb)) {
		g_rx_nonlinear++;
		if (skb_linearize(skb)) {
			skb_free(skb);
			return 0;
		}
	}
	if (skb_queue_len(q) < 4096)
		skb_queue_tail(q, skb);
	else
		skb_free(skb);
	return 0;
}

void napi_gro_receive(struct napi_struct *n, sk_buff_t *skb)
{
	(void)n;
	netif_receive_skb(skb);
}

int (netif_rx)(sk_buff_t *skb)
{
	return netif_receive_skb(skb);
}

void netif_carrier_on(net_device_t *dev)
{
	if (!(dev->flags & IFF_RUNNING))
		dev->carrier_up_count++;
	dev->flags |= IFF_RUNNING;
}

void netif_carrier_off(net_device_t *dev)
{
	if (dev->flags & IFF_RUNNING)
		dev->carrier_down_count++;
	dev->flags &= ~IFF_RUNNING;
}

int netif_carrier_ok(const net_device_t *dev)
{
	return !!(dev->flags & IFF_RUNNING);
}

void netif_dormant_on(net_device_t *dev)
{
	dev->dormant = 1;
}

void netif_dormant_off(net_device_t *dev)
{
	dev->dormant = 0;
}

void netif_stop_queue(net_device_t *dev)
{
	(void)dev;
}

void netif_wake_queue(net_device_t *dev)
{
	(void)dev;
}

int netif_queue_stopped(const net_device_t *dev)
{
	(void)dev;
	return 0;
}

int dev_mc_snapshot(net_device_t *dev, uint8_t (*out)[6], int max, int *all)
{
	(void)dev;
	(void)out;
	(void)max;
	*all = 0;
	return 0;
}

/* ===========================================================================
 * nl80211 clients: hostapd (radio 0) and wpa_supplicant (radio 1)
 * ======================================================================== */

struct nlb {
	u8 buf[8192];
	u32 len;
	struct nlmsghdr *cur;
};

static u32 g_seq = 1;
static u16 g_nl80211_id;
static u32 g_grp_scan, g_grp_mlme;
static u32 g_hp; /* hostapd: requests, frame registrations, owner */
static u32 g_sp; /* wpa_supplicant: requests, owner */
static u32 g_se; /* wpa_supplicant: scan + mlme events */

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

/* per-socket queue of events that arrived while a request waited */
#define EVQ_N 256
#define EVQ_SZ 4096
struct evq {
	u32 port;
	int head, n;
	u8 msg[EVQ_N][EVQ_SZ];
};
static struct evq g_q[3];

static struct evq *q_of(u32 port)
{
	for (int i = 0; i < 3; i++)
		if (g_q[i].port == port)
			return &g_q[i];
	T_ASSERT(0);
	return &g_q[0];
}

static void ev_store(u32 port, const struct nlmsghdr *nlh)
{
	struct evq *q = q_of(port);

	if (nlh->nlmsg_type != g_nl80211_id || nlh->nlmsg_len > EVQ_SZ)
		return;
	if (q->n == EVQ_N) { /* overflow: the oldest goes */
		q->head = (q->head + 1) % EVQ_N;
		q->n--;
	}
	memcpy(q->msg[(q->head + q->n) % EVQ_N], nlh, nlh->nlmsg_len);
	q->n++;
}

static u8 g_rx[65536 + 64];

static void ev_pump(u32 port)
{
	int n;

	while ((n = hn_recv(port, g_rx, sizeof(g_rx))) > 0) {
		const struct nlmsghdr *nlh = (const void *)g_rx;
		int rem = n;

		for (; nlmsg_ok(nlh, rem); nlh = nlmsg_next(nlh, &rem))
			ev_store(port, nlh);
	}
}

/* the oldest queued event of port (cmd: any when 0xff), copied to out */
static bool ev_take(u32 port, u8 cmd, u8 *out, size_t outlen)
{
	struct evq *q = q_of(port);

	ev_pump(port);
	for (int i = 0; i < q->n; i++) {
		u8 *m = q->msg[(q->head + i) % EVQ_N];
		const struct nlmsghdr *nlh = (const void *)m;

		if (cmd != 0xff && gcmd(nlh) != cmd)
			continue;
		if (out)
			memcpy(out, m, min_t(size_t, nlh->nlmsg_len, outlen));
		/* close the gap */
		for (int j = i; j < q->n - 1; j++)
			memcpy(q->msg[(q->head + j) % EVQ_N],
			       q->msg[(q->head + j + 1) % EVQ_N], EVQ_SZ);
		q->n--;
		return true;
	}
	return false;
}

/* The reply to request `seq' (events carry sequence number 0 and may be
 * queued before it: an event caused by the request can be sent before the
 * request's own reply). */
static bool ev_take_reply(u32 port, u8 cmd, u32 seq, u8 *out, size_t outlen)
{
	struct evq *q = q_of(port);

	ev_pump(port);
	for (int i = 0; i < q->n; i++) {
		u8 *m = q->msg[(q->head + i) % EVQ_N];
		const struct nlmsghdr *nlh = (const void *)m;

		if (gcmd(nlh) != cmd || nlh->nlmsg_seq != seq)
			continue;
		if (out)
			memcpy(out, m, min_t(size_t, nlh->nlmsg_len, outlen));
		for (int j = i; j < q->n - 1; j++)
			memcpy(q->msg[(q->head + j) % EVQ_N],
			       q->msg[(q->head + j + 1) % EVQ_N], EVQ_SZ);
		q->n--;
		return true;
	}
	return false;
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
			if (nlh->nlmsg_seq != seq) {
				ev_store(port, nlh);
				continue;
			}
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				ret = ((const struct nlmsgerr *)nlmsg_data(nlh))->error;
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
 * The two radios
 * ======================================================================== */

#define AP_CHAN 6
#define AP_FREQ 2437
static const char g_ssid[] = "likeos-hwsim";
static struct ieee80211_sub_if_data *g_ap, *g_cl;
static struct ieee80211_local *g_lap, *g_lcl;
static u8 g_ap_addr[ETH_ALEN], g_cl_addr[ETH_ALEN];

static struct ieee80211_sub_if_data *sdata_of(net_device_t *dev)
{
	return IEEE80211_DEV_TO_SUB_IF(dev);
}

static void hapd_poll(void);

/* Let time pass: the timer wheel (beacons, PS and scan timers), the
 * radios' tasklets/works (host threads), hostapd's frame handling. */
static void run_ms(int ms)
{
	for (int t = 0; t < ms; t += 5) {
		msleep(5);
		wl_host_tick(1);
		hapd_poll();
	}
}

static bool wait_cond(bool (*cond)(void), int ms)
{
	for (int t = 0; t < ms; t += 5) {
		if (cond())
			return true;
		run_ms(5);
	}
	return cond();
}

/* an event on port, time passing meanwhile */
static int wait_ev(u32 port, u8 cmd, int ms, u8 *out, size_t outlen)
{
	for (int t = 0; t <= ms; t += 5) {
		if (ev_take(port, cmd, out, outlen))
			return 0;
		run_ms(5);
	}
	return -ETIME;
}

static void dev_set_up(net_device_t *dev, bool up)
{
	rtnl_lock();
	T_EQ(dev_change_flags(dev, up ? IFF_UP : 0), 0);
	rtnl_unlock();
}

static void set_iftype(net_device_t *dev, u32 type)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, type);
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
}

/* ---- the BSS's elements ---- */

static u8 *put_ie(u8 *p, u8 id, const void *data, u8 len)
{
	*p++ = id;
	*p++ = len;
	memcpy(p, data, len);
	return p + len;
}

static const u8 g_rates[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
static const u8 g_xrates[] = { 0x30, 0x48, 0x60, 0x6c };
static const u8 g_rsn[] = { 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
			    0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f,
			    0xac, 0x02, 0x00, 0x00 };
/* WMM parameter element, QoS info with U-APSD */
static const u8 g_wmm[] = { 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01, 0x80, 0x00,
			    0x03, 0xa4, 0x00, 0x00, 0x27, 0xa4, 0x00, 0x00,
			    0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00 };

static u8 *bss_ht_ies(u8 *p)
{
	struct ieee80211_ht_cap htc = {};
	struct ieee80211_ht_operation hto = {};

	htc.cap_info = cpu_to_le16(IEEE80211_HT_CAP_SGI_20);
	htc.ampdu_params_info = IEEE80211_HT_MAX_AMPDU_64K;
	htc.mcs.rx_mask[0] = 0xff;
	htc.mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
	p = put_ie(p, WLAN_EID_HT_CAPABILITY, &htc, sizeof(htc));
	hto.primary_chan = AP_CHAN;
	return put_ie(p, WLAN_EID_HT_OPERATION, &hto, sizeof(hto));
}

/* beacon head: header, fixed fields, SSID, rates, DS */
static int bss_head(u8 *f, u16 stype, const u8 *da)
{
	struct ieee80211_mgmt *m = (void *)f;
	u8 ch = AP_CHAN, *p;

	memset(f, 0, 36);
	m->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | stype);
	memcpy(m->da, da, ETH_ALEN);
	memcpy(m->sa, g_ap_addr, ETH_ALEN);
	memcpy(m->bssid, g_ap_addr, ETH_ALEN);
	m->u.beacon.beacon_int = cpu_to_le16(100);
	m->u.beacon.capab_info = cpu_to_le16(WLAN_CAPABILITY_ESS |
					     WLAN_CAPABILITY_PRIVACY |
					     WLAN_CAPABILITY_SHORT_SLOT_TIME);
	p = f + 36;
	p = put_ie(p, WLAN_EID_SSID, g_ssid, (u8)strlen(g_ssid));
	p = put_ie(p, WLAN_EID_SUPP_RATES, g_rates, sizeof(g_rates));
	p = put_ie(p, WLAN_EID_DS_PARAMS, &ch, 1);
	return (int)(p - f);
}

/* beacon tail: extended rates, RSN, HT, WMM */
static int bss_tail(u8 *p0)
{
	u8 *p = p0;

	p = put_ie(p, WLAN_EID_EXT_SUPP_RATES, g_xrates, sizeof(g_xrates));
	p = put_ie(p, WLAN_EID_RSN, g_rsn, sizeof(g_rsn));
	p = bss_ht_ies(p);
	p = put_ie(p, WLAN_EID_VENDOR_SPECIFIC, g_wmm, sizeof(g_wmm));
	return (int)(p - p0);
}

/* ===========================================================================
 * hostapd's side
 * ======================================================================== */

struct hapd {
	bool on;
	int probes, auths, assocs, deauths, eapol_rx;
	u8 last_eapol[16];
	bool sta_added, sta_assoc;
	u8 sta[ETH_ALEN];
	u64 probe_cookie;
	bool probe_acked, probe_status;
	/* UNEXPECTED_4ADDR_FRAME events (a station wants a WDS VLAN) */
	int unexpected_4addr;
	u8 unexpected_4addr_sta[ETH_ALEN];
};
static struct hapd g_h;

static int hapd_send_frame(const u8 *f, int len, bool no_ack)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	nlb_put(&b, NL80211_ATTR_FRAME, f, len);
	if (no_ack)
		nlb_flag(&b, NL80211_ATTR_DONT_WAIT_FOR_ACK);
	return nl_req(g_hp, &b, NULL, NULL);
}

static void hapd_probe_resp(const struct ieee80211_mgmt *req)
{
	u8 f[512];
	int n = bss_head(f, IEEE80211_STYPE_PROBE_RESP, req->sa);

	n += bss_tail(f + n);
	T_EQ(hapd_send_frame(f, n, true), 0);
}

static void hapd_auth(const struct ieee80211_mgmt *req, int len)
{
	struct nl80211_sta_flag_update fl = {
		.mask = BIT(NL80211_STA_FLAG_AUTHENTICATED),
		.set = BIT(NL80211_STA_FLAG_AUTHENTICATED),
	};
	u8 f[64] = {};
	struct ieee80211_mgmt *r = (void *)f;
	struct nlb b;

	if (len < 24 + 6)
		return;
	g_h.auths++;
	if (!g_h.sta_added) {
		/* NL80211_FEATURE_FULL_AP_CLIENT_STATE: the station exists
		 * from its authentication on */
		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_STATION);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
		nlb_put(&b, NL80211_ATTR_MAC, req->sa, ETH_ALEN);
		nlb_put(&b, NL80211_ATTR_STA_SUPPORTED_RATES, g_rates,
			sizeof(g_rates));
		nlb_u16(&b, NL80211_ATTR_STA_LISTEN_INTERVAL, 0);
		nlb_u16(&b, NL80211_ATTR_STA_AID, 1);
		nlb_put(&b, NL80211_ATTR_STA_FLAGS2, &fl, sizeof(fl));
		T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
		g_h.sta_added = true;
		memcpy(g_h.sta, req->sa, ETH_ALEN);
	}
	r->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH);
	memcpy(r->da, req->sa, ETH_ALEN);
	memcpy(r->sa, g_ap_addr, ETH_ALEN);
	memcpy(r->bssid, g_ap_addr, ETH_ALEN);
	r->u.auth.auth_alg = cpu_to_le16(WLAN_AUTH_OPEN);
	r->u.auth.auth_transaction = cpu_to_le16(2);
	r->u.auth.status_code = 0;
	T_EQ(hapd_send_frame(f, 24 + 6, false), 0);
}

static void hapd_assoc(const struct ieee80211_mgmt *req, int len, bool reassoc)
{
	struct nl80211_sta_flag_update fl = {
		.mask = BIT(NL80211_STA_FLAG_ASSOCIATED) | BIT(NL80211_STA_FLAG_WME),
	};
	const u8 *ies = reassoc ? req->u.reassoc_req.variable :
				  req->u.assoc_req.variable;
	const u8 *end = (const u8 *)req + len, *p;
	const u8 *htcap = NULL;
	u8 rates[16], nrates = 0, f[512] = {}, *q;
	bool wme = false;
	struct ieee80211_mgmt *r = (void *)f;
	struct nlb b;
	struct nlattr *n;

	if (ies > end)
		return;
	g_h.assocs++;
	for (p = ies; p + 2 <= end && p + 2 + p[1] <= end; p += 2 + p[1]) {
		if ((p[0] == WLAN_EID_SUPP_RATES || p[0] == WLAN_EID_EXT_SUPP_RATES))
			for (int i = 0; i < p[1] && nrates < sizeof(rates); i++)
				rates[nrates++] = p[2 + i];
		if (p[0] == WLAN_EID_HT_CAPABILITY &&
		    p[1] == sizeof(struct ieee80211_ht_cap))
			htcap = p + 2;
		if (p[0] == WLAN_EID_VENDOR_SPECIFIC && p[1] >= 7 &&
		    p[2] == 0x00 && p[3] == 0x50 && p[4] == 0xf2 && p[5] == 2)
			wme = true;
	}
	T_ASSERT(nrates > 0);
	if (wme)
		fl.set |= BIT(NL80211_STA_FLAG_WME);
	fl.set |= BIT(NL80211_STA_FLAG_ASSOCIATED);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, req->sa, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_STA_SUPPORTED_RATES, rates, nrates);
	nlb_u16(&b, NL80211_ATTR_STA_LISTEN_INTERVAL,
		le16_to_cpu(req->u.assoc_req.listen_interval));
	nlb_u16(&b, NL80211_ATTR_STA_AID, 1);
	nlb_u16(&b, NL80211_ATTR_STA_CAPABILITY,
		le16_to_cpu(req->u.assoc_req.capab_info));
	if (htcap)
		nlb_put(&b, NL80211_ATTR_HT_CAPABILITY, htcap,
			sizeof(struct ieee80211_ht_cap));
	if (wme) {
		n = nlb_nest(&b, NL80211_ATTR_STA_WME);
		nlb_u8(&b, NL80211_STA_WME_UAPSD_QUEUES, 0);
		nlb_u8(&b, NL80211_STA_WME_MAX_SP, 0);
		nlb_nest_end(&b, n);
	}
	nlb_put(&b, NL80211_ATTR_STA_FLAGS2, &fl, sizeof(fl));
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
	g_h.sta_assoc = true;

	r->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
				       (reassoc ? IEEE80211_STYPE_REASSOC_RESP :
						  IEEE80211_STYPE_ASSOC_RESP));
	memcpy(r->da, req->sa, ETH_ALEN);
	memcpy(r->sa, g_ap_addr, ETH_ALEN);
	memcpy(r->bssid, g_ap_addr, ETH_ALEN);
	r->u.assoc_resp.capab_info = cpu_to_le16(WLAN_CAPABILITY_ESS |
						 WLAN_CAPABILITY_PRIVACY |
						 WLAN_CAPABILITY_SHORT_SLOT_TIME);
	r->u.assoc_resp.status_code = 0;
	r->u.assoc_resp.aid = cpu_to_le16(1 | 0xc000);
	q = r->u.assoc_resp.variable;
	q = put_ie(q, WLAN_EID_SUPP_RATES, g_rates, sizeof(g_rates));
	q = put_ie(q, WLAN_EID_EXT_SUPP_RATES, g_xrates, sizeof(g_xrates));
	q = bss_ht_ies(q);
	q = put_ie(q, WLAN_EID_VENDOR_SPECIFIC, g_wmm, sizeof(g_wmm));
	T_EQ(hapd_send_frame(f, (int)(q - f), false), 0);
}

static void hapd_del_station(const u8 *mac)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEL_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	if (mac)
		nlb_put(&b, NL80211_ATTR_MAC, mac, ETH_ALEN);
	nl_req(g_hp, &b, NULL, NULL);
	g_h.sta_added = false;
	g_h.sta_assoc = false;
}

/* hostapd's event loop: management frames, EAPOL, probe status */
static void hapd_poll(void)
{
	static u8 ev[EVQ_SZ];

	if (!g_hp)
		return;
	while (ev_take(g_hp, 0xff, ev, sizeof(ev))) {
		const struct nlmsghdr *nlh = (const void *)ev;
		const struct nlattr *fa = gattr(nlh, NL80211_ATTR_FRAME);
		const struct ieee80211_mgmt *m;
		int len;

		switch (gcmd(nlh)) {
		case NL80211_CMD_FRAME:
			if (!fa || !g_h.on)
				break;
			m = nla_data(fa);
			len = nla_len(fa);
			if (len < 24)
				break;
			if (ieee80211_is_probe_req(m->frame_control)) {
				g_h.probes++;
				hapd_probe_resp(m);
			} else if (ieee80211_is_auth(m->frame_control)) {
				hapd_auth(m, len);
			} else if (ieee80211_is_assoc_req(m->frame_control)) {
				hapd_assoc(m, len, false);
			} else if (ieee80211_is_reassoc_req(m->frame_control)) {
				hapd_assoc(m, len, true);
			} else if (ieee80211_is_deauth(m->frame_control) ||
				   ieee80211_is_disassoc(m->frame_control)) {
				g_h.deauths++;
				hapd_del_station(m->sa);
			}
			break;
		case NL80211_CMD_CONTROL_PORT_FRAME:
			if (!fa)
				break;
			g_h.eapol_rx++;
			memcpy(g_h.last_eapol, nla_data(fa),
			       min_t(int, nla_len(fa), 16));
			break;
		case NL80211_CMD_UNEXPECTED_4ADDR_FRAME: {
			const struct nlattr *a = gattr(nlh, NL80211_ATTR_MAC);

			if (a && nla_len(a) == ETH_ALEN) {
				g_h.unexpected_4addr++;
				memcpy(g_h.unexpected_4addr_sta, nla_data(a),
				       ETH_ALEN);
			}
			break;
		}
		case NL80211_CMD_PROBE_CLIENT: {
			const struct nlattr *c = gattr(nlh, NL80211_ATTR_COOKIE);

			/* the status event, not a request's reply */
			if (nlh->nlmsg_seq == 0 && c &&
			    nla_get_u64(c) == g_h.probe_cookie) {
				g_h.probe_status = true;
				g_h.probe_acked = !!gattr(nlh, NL80211_ATTR_ACK);
			}
			break;
		}
		default:
			break;
		}
	}
}

static void hapd_register_frames(void)
{
	static const u16 stypes[] = {
		IEEE80211_STYPE_AUTH, IEEE80211_STYPE_ASSOC_REQ,
		IEEE80211_STYPE_REASSOC_REQ, IEEE80211_STYPE_PROBE_REQ,
		IEEE80211_STYPE_DISASSOC, IEEE80211_STYPE_DEAUTH,
	};
	struct nlb b;

	for (size_t i = 0; i < ARRAY_SIZE(stypes); i++) {
		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REGISTER_FRAME);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
		nlb_u16(&b, NL80211_ATTR_FRAME_TYPE,
			IEEE80211_FTYPE_MGMT | stypes[i]);
		nlb_put(&b, NL80211_ATTR_FRAME_MATCH, NULL, 0);
		T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
	}
}

static int hapd_start_ap(void)
{
	u8 head[256], tail[256];
	u32 ciph = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_PSK;
	struct nlb b;
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	int hl = bss_head(head, IEEE80211_STYPE_BEACON, bcast);
	int tl = bss_tail(tail);

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_START_AP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	nlb_put(&b, NL80211_ATTR_BEACON_HEAD, head, hl);
	nlb_put(&b, NL80211_ATTR_BEACON_TAIL, tail, tl);
	nlb_u32(&b, NL80211_ATTR_BEACON_INTERVAL, 100);
	nlb_u32(&b, NL80211_ATTR_DTIM_PERIOD, 2);
	nlb_put(&b, NL80211_ATTR_SSID, g_ssid, (int)strlen(g_ssid));
	nlb_u32(&b, NL80211_ATTR_HIDDEN_SSID, NL80211_HIDDEN_SSID_NOT_IN_USE);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, AP_FREQ);
	nlb_u32(&b, NL80211_ATTR_CHANNEL_WIDTH, NL80211_CHAN_WIDTH_20);
	nlb_u32(&b, NL80211_ATTR_CENTER_FREQ1, AP_FREQ);
	nlb_flag(&b, NL80211_ATTR_PRIVACY);
	nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	nlb_u32(&b, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
	nlb_put(&b, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &ciph, 4);
	nlb_u32(&b, NL80211_ATTR_CIPHER_SUITE_GROUP, ciph);
	nlb_put(&b, NL80211_ATTR_AKM_SUITES, &akm, 4);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT_OVER_NL80211);
	nlb_flag(&b, NL80211_ATTR_SOCKET_OWNER);
	return nl_req(g_hp, &b, NULL, NULL);
}

/* the WMM parameters hostapd programs (SET_WIPHY TXQ params) */
static void hapd_txq_params(void)
{
	static const struct { u8 ac; u16 cwmin, cwmax, txop; u8 aifs; } p[] = {
		{ NL80211_AC_VO, 3, 7, 47, 2 }, { NL80211_AC_VI, 7, 15, 94, 2 },
		{ NL80211_AC_BE, 15, 1023, 0, 3 }, { NL80211_AC_BK, 15, 1023, 0, 7 },
	};
	struct nlb b;
	struct nlattr *all, *one;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_WIPHY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	all = nlb_nest(&b, NL80211_ATTR_WIPHY_TXQ_PARAMS);
	for (size_t i = 0; i < ARRAY_SIZE(p); i++) {
		one = nlb_nest(&b, (u16)(i + 1));
		nlb_u8(&b, NL80211_TXQ_ATTR_AC, p[i].ac);
		nlb_u16(&b, NL80211_TXQ_ATTR_TXOP, p[i].txop);
		nlb_u16(&b, NL80211_TXQ_ATTR_CWMIN, p[i].cwmin);
		nlb_u16(&b, NL80211_TXQ_ATTR_CWMAX, p[i].cwmax);
		nlb_u8(&b, NL80211_TXQ_ATTR_AIFS, p[i].aifs);
		nlb_nest_end(&b, one);
	}
	nlb_nest_end(&b, all);
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
}

static void ctrl_port_tx(u32 port, net_device_t *dev, const u8 *dest, u8 msg)
{
	struct nlb b;
	u8 eapol[8] = { 0x02, 0x03, 0x00, 0x04, msg, 0xdd, 0xdd, 0xdd };

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONTROL_PORT_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, dest, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_put(&b, NL80211_ATTR_FRAME, eapol, sizeof(eapol));
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
}

static void new_key(u32 port, net_device_t *dev, const u8 *mac, u8 idx,
		    const u8 *key, bool deflt)
{
	struct nlb b;
	struct nlattr *k;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	if (mac)
		nlb_put(&b, NL80211_ATTR_MAC, mac, ETH_ALEN);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, key, 16);
	nlb_u32(&b, NL80211_KEY_CIPHER, WLAN_CIPHER_SUITE_CCMP);
	nlb_u8(&b, NL80211_KEY_IDX, idx);
	nlb_put(&b, NL80211_KEY_SEQ, "\0\0\0\0\0\0", 6);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	if (!deflt)
		return;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_u8(&b, NL80211_KEY_IDX, idx);
	nlb_flag(&b, NL80211_KEY_DEFAULT);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
}

static void authorize(u32 port, net_device_t *dev, const u8 *peer, bool on)
{
	struct nl80211_sta_flag_update fl = {
		.mask = BIT(NL80211_STA_FLAG_AUTHORIZED),
		.set = on ? BIT(NL80211_STA_FLAG_AUTHORIZED) : 0,
	};
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, peer, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_STA_FLAGS2, &fl, sizeof(fl));
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
}

/* ---- data ---- */

static void send_eth(net_device_t *dev, const u8 *da, int len, u8 fill)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 14 + 128);
	u8 *p;

	T_ASSERT(skb);
	skb_reserve(skb, 128);
	p = skb_put(skb, (unsigned int)len + 14);
	memcpy(p, da, ETH_ALEN);
	memcpy(p + 6, dev->dev_addr, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	for (int i = 0; i < len; i++)
		p[14 + i] = (u8)(fill + i);
	skb->dev = dev;
	skb->protocol = ETH_P_IP;
	dev->xmit(skb, dev);
}

/* one delivered frame of q matching (len, fill) within a second (the
 * others are dropped) */
static bool got_eth(struct sk_buff_head *q, int len, u8 fill, const u8 *da)
{
	for (int t = 0; t < 1000; t += 5) {
		sk_buff_t *skb;

		while ((skb = skb_dequeue(q))) {
			bool ok = skb->len == (u32)len + 14 &&
				  skb->data[12] == 0x08 &&
				  (!da || ether_addr_equal(skb->data, da));

			for (int i = 0; ok && i < len; i++)
				if (skb->data[14 + i] != (u8)(fill + i))
					ok = false;
			skb_free(skb);
			if (ok)
				return true;
		}
		run_ms(5);
	}
	return false;
}

static struct sta_info *ap_sta(void)
{
	return sta_info_get(g_ap, g_cl_addr);
}

/* ===========================================================================
 * Group hwsim-e2e
 * ======================================================================== */


#include "cb_rec.h"

static void t_boot_radios(void)
{
	struct ieee80211_sub_if_data *s[2];
	int n = 0;

	T_EQ(wl_init_init_mac80211_hwsim(), 0);
	for (int i = 1; i < 64 && n < 2; i++) {
		net_device_t *dev = dev_get_by_index(i);

		if (!dev)
			continue;
		if (dev->ieee80211_ptr)
			s[n++] = sdata_of(dev);
		dev_put(dev);
	}
	T_EQ(n, 2);
	g_dev_a = s[0]->dev;
	g_dev_b = s[1]->dev;
	g_ap = s[0];
	g_cl = s[1];
	g_lap = g_ap->local;
	g_lcl = g_cl->local;
	T_ASSERT(g_lap != g_lcl);
	T_ASSERT(!strncmp(g_dev_a->name, "wlan", 4));
	memcpy(g_ap_addr, g_dev_a->dev_addr, ETH_ALEN);
	memcpy(g_cl_addr, g_dev_b->dev_addr, ETH_ALEN);
	T_ASSERT(!ether_addr_equal(g_ap_addr, g_cl_addr));
	/* the driver's capabilities as the stack offers them */
	T_ASSERT(g_lap->hw.wiphy->interface_modes & BIT(NL80211_IFTYPE_AP));
	T_ASSERT(!(g_lap->hw.wiphy->flags & WIPHY_FLAG_SUPPORTS_MLO));
	T_ASSERT(ieee80211_hw_check(&g_lap->hw, SUPPORTS_PS));
	T_ASSERT(ieee80211_hw_check(&g_lap->hw, HOST_BROADCAST_PS_BUFFERING));
	T_ASSERT(g_lap->hw.wiphy->features & NL80211_FEATURE_FULL_AP_CLIENT_STATE);

	g_hp = hn_open(1);
	g_sp = hn_open(1);
	g_se = hn_open(1);
	g_q[0].port = g_hp;
	g_q[1].port = g_sp;
	g_q[2].port = g_se;
	{
		struct nlb b;

		nlb_start(&b, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
		nlb_put(&b, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
		T_EQ(nl_req(g_sp, &b, resolve_cb, NULL), 0);
		T_ASSERT(g_nl80211_id >= GENL_MIN_ID);
	}
	hn_join(g_se, g_grp_scan);
	hn_join(g_se, g_grp_mlme);
	/* hostapd listens to the mlme group too (PROBE_CLIENT status) */
	hn_join(g_hp, g_grp_mlme);
	/* the client's driver calls are recorded from its interface's start */
	T_ASSERT(g_lcl->ops->add_interface && g_lcl->ops->conf_tx &&
		 g_lcl->ops->add_chanctx && g_lcl->ops->change_chanctx &&
		 g_lcl->ops->link_info_changed && g_lcl->ops->vif_cfg_changed &&
		 (g_lcl->ops->sta_state ||
		  (g_lcl->ops->sta_add && g_lcl->ops->sta_remove)) &&
		 g_lcl->ops->set_key);
	cb_install(g_lcl, g_cl, g_ap_addr);
	/* the check itself: a link without EDCA parameters at its channel,
	 * and calls out of order, are found */
	{
		static const u8 kinds[] = { CB_ADD_CTX, CB_LINK_INFO, CB_CONF_TX,
					    CB_STA_ADD, CB_VIF_CFG, CB_LINK_INFO };
		int mark = cb_mark();

		for (int i = 0; i < (int)ARRAY_SIZE(kinds); i++) {
			struct cb_rec *r = cb_add(kinds[i]);

			r->changed = i == 1 ? (BSS_CHANGED_BSSID |
					       BSS_CHANGED_BASIC_RATES |
					       BSS_CHANGED_BEACON_INT) :
				     i == 4 ? BSS_CHANGED_ASSOC :
				     i == 5 ? BSS_CHANGED_QOS : 0;
			r->ac = IEEE80211_AC_VO;
			if (!i)
				r->missing = 1;
		}
		if (!g_cl_orig->sta_state) {
			T_ASSERT(!cb_check_connect(mark));
			g_cb[0].missing = 0;
			T_ASSERT(cb_check_connect(mark));
			/* the station before the AP's EDCA parameters */
			g_cb[2].kind = CB_STA_ADD;
			g_cb[3].kind = CB_CONF_TX;
			T_ASSERT(!cb_check_connect(mark));
		}
		cb_mark();
	}
}

static bool c_beacons(void)
{
	return g_lcl->hw.conf.chandef.chan != NULL;
}

static void t_ap_start(void)
{
	struct ieee80211_tim_ie *tim;
	sk_buff_t *skb;
	u16 toff = 0, tlen = 0;

	/* hostapd: AP mode, then up */
	set_iftype(g_dev_a, NL80211_IFTYPE_AP);
	T_EQ(g_ap->vif.type, NL80211_IFTYPE_AP);
	dev_set_up(g_dev_a, true);
	T_ASSERT(ieee80211_sdata_running(g_ap));
	T_ASSERT(!netif_carrier_ok(g_dev_a));
	hapd_register_frames();
	T_EQ(hapd_start_ap(), 0);
	g_h.on = true;
	/* a second START_AP is refused */
	T_EQ(hapd_start_ap(), -EALREADY);
	hapd_txq_params();
	T_ASSERT(netif_carrier_ok(g_dev_a));
	T_ASSERT(g_ap->vif.bss_conf.enable_beacon);
	T_EQ(g_ap->vif.bss_conf.beacon_int, 100);
	T_EQ(g_ap->vif.bss_conf.dtim_period, 2);
	T_EQ(g_ap->vif.cfg.ssid_len, strlen(g_ssid));
	T_ASSERT(rcu_access_pointer(g_ap->vif.bss_conf.chanctx_conf));
	T_ASSERT(g_ap->vif.bss_conf.qos);
	/* the beacon the driver gets: head, TIM, tail */
	skb = ieee80211_beacon_get_tim(&g_lap->hw, &g_ap->vif, &toff, &tlen, 0);
	T_ASSERT(skb);
	T_ASSERT(toff > 36 && tlen >= 6);
	tim = (void *)(skb->data + toff + 2);
	T_EQ(skb->data[toff], WLAN_EID_TIM);
	T_EQ(tim->dtim_period, 2);
	T_ASSERT(ieee80211_is_beacon(((struct ieee80211_hdr *)skb->data)->frame_control));
	kfree_skb(skb);
	/* the template too, and the probe response template (none) */
	skb = ieee80211_beacon_get_template(&g_lap->hw, &g_ap->vif, NULL, 0);
	T_ASSERT(skb);
	kfree_skb(skb);
	T_ASSERT(!ieee80211_proberesp_get(&g_lap->hw, &g_ap->vif));
	/* the client radio up: EDCA defaults for every AC right away */
	dev_set_up(g_dev_b, true);
	T_ASSERT(ieee80211_sdata_running(g_cl));
	T_ASSERT(cb_find(0, CB_ADD_IF, 0, -1) >= 0);
	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++) {
		T_ASSERT(g_cl_txq_set[ac]);
		T_ASSERT(g_cl_txq[ac].cw_min && g_cl_txq[ac].aifs);
	}
	T_ASSERT(!g_cl->vif.bss_conf.qos); /* a client: no QoS yet */
	run_ms(300); /* beacons go out */
}

static int g_scan_found;
static void scan_cb(const struct nlmsghdr *nlh, void *ctx)
{
	struct nlattr *bss[NL80211_BSS_MAX + 1];
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_BSS);

	(void)ctx;
	if (!a)
		return;
	T_EQ(nla_parse_nested_deprecated(bss, NL80211_BSS_MAX, a, NULL, NULL), 0);
	if (bss[NL80211_BSS_BSSID] &&
	    ether_addr_equal(nla_data(bss[NL80211_BSS_BSSID]), g_ap_addr))
		g_scan_found++;
}

static void t_scan(void)
{
	struct nlb b;
	struct nlattr *n;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "", 0);
	nlb_nest_end(&b, n);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
	nlb_u32(&b, 1, AP_FREQ);
	nlb_nest_end(&b, n);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_se, NL80211_CMD_NEW_SCAN_RESULTS, 5000, NULL, 0), 0);
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	g_scan_found = 0;
	T_EQ(nl_req(g_sp, &b, scan_cb, NULL), 0);
	T_EQ(g_scan_found, 1);
	/* the AP answered the probe request (hostapd) */
	T_ASSERT(g_h.probes >= 1);
}

static bool c_connected(void)
{
	return g_cl->vif.cfg.assoc;
}

static void do_connect(void)
{
	static const u8 rsn[] = { 0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
				  0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				  0x00, 0x0f, 0xac, 0x02, 0x00, 0x00 };
	u32 ciph = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_PSK;
	static u8 ev[EVQ_SZ];
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_AUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap_addr, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, AP_FREQ);
	nlb_put(&b, NL80211_ATTR_SSID, g_ssid, (int)strlen(g_ssid));
	nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_se, NL80211_CMD_AUTHENTICATE, 3000, NULL, 0), 0);
	T_ASSERT(g_h.auths >= 1);
	T_ASSERT(ap_sta() && ap_sta()->sta_state == IEEE80211_STA_AUTH);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_ASSOCIATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap_addr, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, AP_FREQ);
	nlb_put(&b, NL80211_ATTR_SSID, g_ssid, (int)strlen(g_ssid));
	nlb_put(&b, NL80211_ATTR_IE, rsn, sizeof(rsn));
	nlb_u32(&b, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
	nlb_put(&b, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &ciph, 4);
	nlb_u32(&b, NL80211_ATTR_CIPHER_SUITE_GROUP, ciph);
	nlb_put(&b, NL80211_ATTR_AKM_SUITES, &akm, 4);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT_OVER_NL80211);
	nlb_flag(&b, NL80211_ATTR_SOCKET_OWNER);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_se, NL80211_CMD_CONNECT, 3000, ev, sizeof(ev)), 0);
	T_EQ(nla_get_u16(gattr((void *)ev, NL80211_ATTR_STATUS_CODE)), 0);
	T_ASSERT(wait_cond(c_connected, 1000));
	T_ASSERT(netif_carrier_ok(g_dev_b));
	T_ASSERT(g_dev_b->dormant);
	T_ASSERT(ap_sta() && ap_sta()->sta_state == IEEE80211_STA_ASSOC);
	T_ASSERT(ap_sta()->sta.wme);
	T_ASSERT(ap_sta()->sta.deflink.ht_cap.ht_supported);
	T_EQ(ap_sta()->sta.aid, 1);
}

static const u8 g_tk[16] = { 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
			     0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf };
static const u8 g_gtk[16] = { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
			      0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20 };

static int g_hs_before;
static bool c_eapol_at_ap(void)
{
	return g_h.eapol_rx > g_hs_before;
}

/* the 4-way handshake frames over the control port, both directions */
static void do_handshake(void)
{
	static u8 ev[EVQ_SZ];
	const struct nlattr *fa;

	/* msg 1: hostapd -> client (the supplicant sees it over nl80211) */
	ctrl_port_tx(g_hp, g_dev_a, g_cl_addr, 1);
	T_EQ(wait_ev(g_sp, NL80211_CMD_CONTROL_PORT_FRAME, 2000, ev, sizeof(ev)), 0);
	fa = gattr((void *)ev, NL80211_ATTR_FRAME);
	T_ASSERT(fa && nla_len(fa) == 8 && ((u8 *)nla_data(fa))[4] == 1);
	T_ASSERT(ether_addr_equal(nla_data(gattr((void *)ev, NL80211_ATTR_MAC)),
				  g_ap_addr));
	/* msg 2: client -> hostapd */
	g_hs_before = g_h.eapol_rx;
	ctrl_port_tx(g_sp, g_dev_b, g_ap_addr, 2);
	T_ASSERT(wait_cond(c_eapol_at_ap, 2000));
	T_EQ(g_h.last_eapol[4], 2);
	/* msg 3, 4 */
	ctrl_port_tx(g_hp, g_dev_a, g_cl_addr, 3);
	T_EQ(wait_ev(g_sp, NL80211_CMD_CONTROL_PORT_FRAME, 2000, ev, sizeof(ev)), 0);
	g_hs_before = g_h.eapol_rx;
	ctrl_port_tx(g_sp, g_dev_b, g_ap_addr, 4);
	T_ASSERT(wait_cond(c_eapol_at_ap, 2000));
	T_EQ(g_h.last_eapol[4], 4);
	/* keys on both sides, then the ports */
	new_key(g_hp, g_dev_a, g_cl_addr, 0, g_tk, false);
	new_key(g_hp, g_dev_a, NULL, 1, g_gtk, true);
	new_key(g_sp, g_dev_b, g_ap_addr, 0, g_tk, false);
	new_key(g_sp, g_dev_b, NULL, 1, g_gtk, false);
	authorize(g_hp, g_dev_a, g_cl_addr, true);
	authorize(g_sp, g_dev_b, g_ap_addr, true);
	T_ASSERT(!g_dev_b->dormant);
	T_ASSERT(test_sta_flag(ap_sta(), WLAN_STA_AUTHORIZED));
	T_EQ(atomic_read(&g_ap->u.ap.num_mcast_sta), 1);
	/* the pairwise key went to hwsim ("hardware"), the group key not */
	T_ASSERT(rcu_access_pointer(ap_sta()->ptk[0]));
	T_ASSERT(rcu_access_pointer(ap_sta()->ptk[0])->flags &
		 KEY_FLAG_UPLOADED_TO_HARDWARE);
	T_ASSERT(rcu_access_pointer(g_ap->deflink.default_multicast_key));
}

static void t_connect(void)
{
	int from = cb_mark();

	do_connect();
	T_ASSERT(cb_check_connect(from));
	do_handshake();
	T_ASSERT(cb_find(from, CB_SET_KEY, SET_KEY, -1) > 0);
	if (g_cl_orig->sta_state)
		T_ASSERT(cb_find(from, CB_STA_STATE,
				 IEEE80211_STA_ASSOC << 8 |
				 IEEE80211_STA_AUTHORIZED, -1) > 0);
}

static void data_both_ways(int rounds, int len)
{
	for (int r = 0; r < rounds; r++) {
		u8 fill = (u8)(r * 13 + 1);

		skb_queue_purge(&g_rx_a);
		skb_queue_purge(&g_rx_b);
		/* client -> AP's own stack */
		send_eth(g_dev_b, g_ap_addr, len, fill);
		run_ms(10);
		T_ASSERT(got_eth(&g_rx_a, len, fill, g_ap_addr));
		/* AP -> client */
		send_eth(g_dev_a, g_cl_addr, len, (u8)(fill + 1));
		run_ms(10);
		T_ASSERT(got_eth(&g_rx_b, len, (u8)(fill + 1), g_cl_addr));
	}
}

static void t_data(void)
{
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	data_both_ways(20, 1000);
	/* small and large frames */
	data_both_ways(2, 46);
	data_both_ways(2, 1500);
	/* group frames from the AP (GTK, software CCMP) */
	skb_queue_purge(&g_rx_b);
	send_eth(g_dev_a, bcast, 300, 7);
	run_ms(20);
	T_ASSERT(got_eth(&g_rx_b, 300, 7, bcast));
	/* a group frame from the client reaches the AP's stack and is sent
	 * back out to the BSS (the client drops its own echo) */
	skb_queue_purge(&g_rx_a);
	send_eth(g_dev_b, bcast, 200, 9);
	run_ms(20);
	T_ASSERT(got_eth(&g_rx_a, 200, 9, bcast));
	/* the station counters */
	T_ASSERT(ap_sta()->deflink.rx_stats.packets > 20);
}

/* a frame for another station of the BSS goes back out of the AP; isolated
 * BSSs keep it */
static void t_bridge(void)
{
	static const u8 other[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x77, 0x00, 0x01 };
	u64 tx0 = g_dev_a->tx_packets;

	/* unknown destination: up to the AP's stack (a bridge would take it) */
	skb_queue_purge(&g_rx_a);
	send_eth(g_dev_b, other, 100, 3);
	run_ms(10);
	T_ASSERT(got_eth(&g_rx_a, 100, 3, other));
	(void)tx0;
}

/* ---- client power save, frames held at the AP ---- */

static bool c_cl_dozes(void)
{
	return (g_lcl->hw.conf.flags & IEEE80211_CONF_PS) &&
	       ap_sta() && test_sta_flag(ap_sta(), WLAN_STA_PS_STA);
}

static bool c_cl_awake_at_ap(void)
{
	return ap_sta() && !test_sta_flag(ap_sta(), WLAN_STA_PS_STA);
}

static void set_power_save(bool on)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_POWER_SAVE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_u32(&b, NL80211_ATTR_PS_STATE,
		on ? NL80211_PS_ENABLED : NL80211_PS_DISABLED);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
}

static int count_eth(struct sk_buff_head *q, int len)
{
	sk_buff_t *skb;
	int n = 0;

	run_ms(20);
	while ((skb = skb_dequeue(q))) {
		if (skb->len == (u32)len + 14)
			n++;
		skb_free(skb);
	}
	return n;
}

static void t_ps_pspoll(void)
{
	struct ps_data *ps = &g_ap->u.ap.ps;
	int got;

	/* no dynamic timeout: the client dozes at once and polls */
	g_lcl->dynamic_ps_forced_timeout = 0;
	set_power_save(true);
	T_ASSERT(wait_cond(c_cl_dozes, 2000));
	T_EQ(g_lcl->ps_sdata, g_cl);
	T_EQ(atomic_read(&ps->num_sta_ps), 1);
	/* the AP holds frames for it and tells it in the TIM */
	skb_queue_purge(&g_rx_b);
	for (int i = 0; i < 3; i++)
		send_eth(g_dev_a, g_cl_addr, 500, (u8)(40 + i));
	T_ASSERT(ap_sta()->tim_set);
	T_ASSERT(ps->tim[0] & BIT(1));
	{
		sk_buff_t *bcn;
		u16 toff, tlen;

		bcn = ieee80211_beacon_get_tim(&g_lap->hw, &g_ap->vif, &toff,
					       &tlen, 0);
		T_ASSERT(bcn);
		T_ASSERT(ieee80211_check_tim((void *)(bcn->data + toff + 2),
					     (u8)(tlen - 2), 1, false));
		T_ASSERT(!ieee80211_check_tim((void *)(bcn->data + toff + 2),
					      (u8)(tlen - 2), 2, false));
		kfree_skb(bcn);
	}
	/* beacon -> PS-Poll -> one frame with MoreData -> PS-Poll ... */
	run_ms(600);
	got = count_eth(&g_rx_b, 500);
	T_EQ(got, 3);
	T_ASSERT(!ap_sta()->tim_set);
	T_ASSERT(!g_lcl->pspolling);
	/* still dozing as far as the AP knows */
	T_ASSERT(test_sta_flag(ap_sta(), WLAN_STA_PS_STA));
}

static void t_ps_dtim_group(void)
{
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	struct ps_data *ps = &g_ap->u.ap.ps;

	/* group frames wait for the DTIM beacon while the client dozes */
	skb_queue_purge(&g_rx_b);
	send_eth(g_dev_a, bcast, 333, 5);
	send_eth(g_dev_a, bcast, 333, 6);
	T_EQ(skb_queue_len(&ps->bc_buf), 2);
	run_ms(600);
	T_EQ(skb_queue_len(&ps->bc_buf), 0);
	T_EQ(count_eth(&g_rx_b, 333), 2);
}

static void t_ps_dynamic(void)
{
	/* with a dynamic timeout: data wakes the client (PM=0 null frame),
	 * it dozes again after the timeout */
	g_lcl->dynamic_ps_forced_timeout = 100;
	set_power_save(false);
	T_ASSERT(wait_cond(c_cl_awake_at_ap, 1000));
	T_ASSERT(!(g_lcl->hw.conf.flags & IEEE80211_CONF_PS));
	set_power_save(true);
	T_ASSERT(wait_cond(c_cl_dozes, 3000));
	skb_queue_purge(&g_rx_a);
	send_eth(g_dev_b, g_ap_addr, 120, 77);
	T_ASSERT(wait_cond(c_cl_awake_at_ap, 1000));
	T_ASSERT(got_eth(&g_rx_a, 120, 77, g_ap_addr));
	/* idle again: back to doze */
	T_ASSERT(wait_cond(c_cl_dozes, 3000));
	/* frames for it: the TIM wakes it */
	skb_queue_purge(&g_rx_b);
	send_eth(g_dev_a, g_cl_addr, 222, 1);
	send_eth(g_dev_a, g_cl_addr, 222, 2);
	run_ms(600);
	T_EQ(count_eth(&g_rx_b, 222), 2);
	set_power_save(false);
	T_ASSERT(wait_cond(c_cl_awake_at_ap, 1000));
	T_EQ(atomic_read(&g_ap->u.ap.ps.num_sta_ps), 0);
	g_lcl->dynamic_ps_forced_timeout = -1;
}

/* A U-APSD station (the AP's side): a trigger frame on a delivery-enabled
 * AC starts a service period that ends with EOSP. */
static void inject_to_ap(const u8 *frame, int len)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 64);
	struct ieee80211_rx_status *st;

	T_ASSERT(skb);
	skb_put_data(skb, frame, (unsigned int)len);
	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));
	st->freq = AP_FREQ;
	st->band = NL80211_BAND_2GHZ;
	st->signal = -40;
	st->encoding = RX_ENC_LEGACY;
	ieee80211_rx_irqsafe(&g_lap->hw, skb);
}

static int qos_null(u8 *f, u8 tid, bool pm)
{
	struct ieee80211_qos_hdr *h = (void *)f;

	memset(f, 0, sizeof(*h));
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
				       IEEE80211_STYPE_QOS_NULLFUNC |
				       IEEE80211_FCTL_TODS |
				       (pm ? IEEE80211_FCTL_PM : 0));
	memcpy(h->addr1, g_ap_addr, ETH_ALEN);
	memcpy(h->addr2, g_cl_addr, ETH_ALEN);
	memcpy(h->addr3, g_ap_addr, ETH_ALEN);
	h->qos_ctrl = cpu_to_le16(tid);
	return sizeof(*h);
}

static void t_ps_uapsd(void)
{
	struct sta_info *sta = ap_sta();
	u8 f[64];

	/* the station announces itself as U-APSD on all ACs, max SP 2 */
	sta->sta.uapsd_queues = IEEE80211_WMM_IE_STA_QOSINFO_AC_MASK;
	sta->sta.max_sp = 1;
	/* it dozes (PM=1 QoS null on BE) */
	inject_to_ap(f, qos_null(f, 0, true));
	run_ms(20);
	T_ASSERT(test_sta_flag(sta, WLAN_STA_PS_STA));
	skb_queue_purge(&g_rx_b);
	for (int i = 0; i < 3; i++)
		send_eth(g_dev_a, g_cl_addr, 400, (u8)(60 + i));
	/* all ACs delivery-enabled: the TIM still tells */
	T_ASSERT(sta->tim_set);
	/* trigger: two frames, the last with EOSP */
	inject_to_ap(f, qos_null(f, 0, true));
	run_ms(30);
	T_EQ(count_eth(&g_rx_b, 400), 2);
	T_ASSERT(sta->tim_set);
	/* the next service period: the last one, then a QoS null with EOSP */
	clear_sta_flag(sta, WLAN_STA_SP);
	inject_to_ap(f, qos_null(f, 0, true));
	run_ms(30);
	T_EQ(count_eth(&g_rx_b, 400), 1);
	T_ASSERT(!sta->tim_set);
	/* nothing left: a trigger gets the QoS null alone */
	clear_sta_flag(sta, WLAN_STA_SP);
	inject_to_ap(f, qos_null(f, 0, true));
	run_ms(30);
	/* awake again (PM=0) */
	inject_to_ap(f, qos_null(f, 0, false));
	run_ms(20);
	T_ASSERT(!test_sta_flag(sta, WLAN_STA_PS_STA));
	sta->sta.uapsd_queues = 0;
	sta->sta.max_sp = 0;
	data_both_ways(2, 300);
}

/* the client fragments above the threshold (hwsim has no TX fragmentation);
 * the AP reassembles */
static void t_fragmentation(void)
{
	struct nlb b;
	unsigned long frag0 = g_lcl->dot11TransmittedFragmentCount;
	struct sta_info *csta = sta_info_get(g_cl, g_ap_addr);

	/* frames of an A-MPDU session are never fragmented: no sessions
	 * (minstrel_ht started some for the HT peer by now) */
	T_ASSERT(csta);
	set_sta_flag(csta, WLAN_STA_BLOCK_BA);
	for (u16 tid = 0; tid < 8; tid++)
		ieee80211_stop_tx_ba_session(&csta->sta, tid);
	run_ms(100);

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_WIPHY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FRAG_THRESHOLD, 400);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
	T_EQ(g_lcl->hw.wiphy->frag_threshold, 400);
	skb_queue_purge(&g_rx_a);
	for (int i = 0; i < 5; i++) {
		send_eth(g_dev_b, g_ap_addr, 1400, (u8)(90 + i));
		run_ms(10);
		T_ASSERT(got_eth(&g_rx_a, 1400, (u8)(90 + i), g_ap_addr));
	}
	T_ASSERT(g_lcl->dot11TransmittedFragmentCount >= frag0 + 5 * 4);
	/* off again */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_WIPHY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FRAG_THRESHOLD, (u32)-1);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
	clear_sta_flag(csta, WLAN_STA_BLOCK_BA);
	data_both_ways(2, 1400);
}

/* A TX A-MPDU session AP -> client over the air (ADDBA request, the
 * client's ADDBA response, frames marked for aggregation). */
static bool c_agg_oper(void)
{
	struct tid_ampdu_tx *t = rcu_access_pointer(ap_sta()->ampdu_mlme.tid_tx[0]);

	return t && test_bit(HT_AGG_STATE_OPERATIONAL, &t->state);
}

static void t_ampdu(void)
{
	struct sta_info *csta;

	int ret = ieee80211_start_tx_ba_session(&ap_sta()->sta, 0, 0);

	/* minstrel_ht may have started it already (HT peer, traffic) */
	T_ASSERT(ret == 0 || ret == -EAGAIN);
	T_ASSERT(wait_cond(c_agg_oper, 3000));
	/* the client has a receive session for TID 0 */
	rcu_read_lock();
	csta = sta_info_get(g_cl, g_ap_addr);
	T_ASSERT(csta && rcu_access_pointer(csta->ampdu_mlme.tid_rx[0]));
	rcu_read_unlock();
	data_both_ways(10, 1000);
	T_EQ(ieee80211_stop_tx_ba_session(&ap_sta()->sta, 0), 0);
	run_ms(100);
	T_ASSERT(!rcu_access_pointer(ap_sta()->ampdu_mlme.tid_tx[0]));
	data_both_ways(2, 1000);
}

static bool c_probe_status(void)
{
	return g_h.probe_status;
}

static void t_probe_client(void)
{
	static u8 ev[EVQ_SZ];
	struct nlb b;
	const struct nlattr *c;
	u32 seq;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_PROBE_CLIENT);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_cl_addr, ETH_ALEN);
	seq = b.cur->nlmsg_seq;
	g_h.probe_status = false;
	T_EQ(hn_send(g_hp, b.buf, b.len), 0);
	/* the reply carries the cookie; it is taken by its sequence number:
	 * the status event (same command, same cookie) may be queued first
	 * when the frame's TX status is reported before the request returns,
	 * and stays queued for hostapd's poll below */
	for (int t = 0; t < 100 && !ev_take_reply(g_hp, NL80211_CMD_PROBE_CLIENT,
						  seq, ev, sizeof(ev)); t += 5)
		msleep(5);
	c = gattr((void *)ev, NL80211_ATTR_COOKIE);
	T_ASSERT(c && gcmd((void *)ev) == NL80211_CMD_PROBE_CLIENT &&
		 ((struct nlmsghdr *)ev)->nlmsg_seq == seq);
	g_h.probe_cookie = nla_get_u64(c);
	T_ASSERT(wait_cond(c_probe_status, 1000));
	T_ASSERT(g_h.probe_acked);
}

static bool c_disconnected(void)
{
	return !g_cl->vif.cfg.assoc;
}

static bool c_ap_sta_gone(void)
{
	return !ap_sta();
}

static void t_deauth(void)
{
	struct nlb b;
	int from = cb_mark(), prep, gone, disassoc;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEAUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap_addr, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_REASON_CODE, WLAN_REASON_DEAUTH_LEAVING);
	T_EQ(nl_req(g_sp, &b, NULL, NULL), 0);
	T_ASSERT(wait_cond(c_disconnected, 1000));
	/* the driver calls: (the deauthentication protected and sent,)
	 * then -- hwsim does not keep the AP's station until it heard of
	 * the disassociation -- the station gone, then the association */
	prep = g_cl_orig->mgd_prepare_tx ?
		       cb_find(from, CB_PREP_TX, IEEE80211_STYPE_DEAUTH, -1) :
		       from;
	gone = g_cl_orig->sta_state ?
		       cb_find(from, CB_STA_STATE,
			       IEEE80211_STA_NONE << 8 | IEEE80211_STA_NOTEXIST, -1) :
		       cb_find(from, CB_STA_REMOVE, 0, -1);
	disassoc = cb_find(from, CB_VIF_CFG, BSS_CHANGED_ASSOC, -1);
	if (!(prep >= 0 && gone >= prep && disassoc > gone))
		cb_dump(from);
	T_ASSERT(prep >= 0 && gone >= prep && disassoc > gone);
	/* back to the default EDCA parameters */
	T_ASSERT(cb_find(disassoc, CB_CONF_TX, 0, IEEE80211_AC_VO) > disassoc);
	T_ASSERT(!g_cl->vif.bss_conf.qos);
	/* hostapd saw the deauthentication and removed the station */
	T_ASSERT(wait_cond(c_ap_sta_gone, 1000));
	T_ASSERT(g_h.deauths >= 1);
	T_EQ(atomic_read(&g_ap->u.ap.num_mcast_sta), 0);
	T_EQ(atomic_read(&g_ap->u.ap.ps.num_sta_ps), 0);
	/* data from the gone station: hostapd hears of it (spurious) */
	send_eth(g_dev_b, g_ap_addr, 100, 1);
	run_ms(20);
}

/* ===========================================================================
 * AP VLANs (hostapd's dynamic VLANs) and WDS (4-address) stations
 * ======================================================================== */

static int g_new_ifindex;
static void new_iface_cb(const struct nlmsghdr *nlh, void *ctx)
{
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_IFINDEX);

	(void)ctx;
	if (a)
		g_new_ifindex = (int)nla_get_u32(a);
}

/* NEW_INTERFACE on the wiphy of `on' (use_4addr < 0: no attribute;
 * mac: the address to create it with, or NULL) */
static int new_iface_mac(net_device_t *on, const char *name, u32 type,
			 int use_4addr, const u8 *mac, net_device_t **out)
{
	struct nlb b;
	int err;

	g_new_ifindex = 0;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)on->ifindex);
	nlb_put(&b, NL80211_ATTR_IFNAME, name, (int)strlen(name) + 1);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, type);
	if (use_4addr >= 0)
		nlb_u8(&b, NL80211_ATTR_4ADDR, (u8)use_4addr);
	if (mac)
		nlb_put(&b, NL80211_ATTR_MAC, mac, ETH_ALEN);
	err = nl_req(g_hp, &b, new_iface_cb, NULL);
	if (err)
		return err;
	T_ASSERT(g_new_ifindex > 0);
	*out = dev_get_by_index(g_new_ifindex);
	T_ASSERT(*out);
	dev_put(*out);
	return 0;
}

static int new_iface(net_device_t *on, const char *name, u32 type,
		     int use_4addr, net_device_t **out)
{
	return new_iface_mac(on, name, type, use_4addr, NULL, out);
}

static void del_iface(net_device_t *dev)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEL_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
}

static int dev_up_err(net_device_t *dev)
{
	int err;

	rtnl_lock();
	err = dev_change_flags(dev, IFF_UP);
	rtnl_unlock();
	return err;
}

/* SET_STATION with NL80211_ATTR_STA_VLAN (hostapd's ap_set_sta_vlan) */
static int set_sta_vlan(const u8 *mac, int vlan_ifindex)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, mac, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_STA_VLAN, (u32)vlan_ifindex);
	return nl_req(g_hp, &b, NULL, NULL);
}

static int set_4addr(u32 port, net_device_t *dev, u32 type, u8 on)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)dev->ifindex);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, type);
	nlb_u8(&b, NL80211_ATTR_4ADDR, on);
	return nl_req(port, &b, NULL, NULL);
}

/* the AP's station of the client, wherever it is (AP or a VLAN) */
static struct sta_info *bss_sta(void)
{
	return sta_info_get_bss(g_ap, g_cl_addr);
}

static bool c_bss_sta_gone(void)
{
	return !bss_sta();
}

static void cl_deauth(void)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEAUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_b->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap_addr, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_REASON_CODE, WLAN_REASON_DEAUTH_LEAVING);
	nl_req(g_sp, &b, NULL, NULL);
	T_ASSERT(wait_cond(c_disconnected, 1000));
	T_ASSERT(wait_cond(c_bss_sta_gone, 1000));
	ev_take(g_sp, 0xff, NULL, 0);
	while (ev_take(g_se, 0xff, NULL, 0))
		;
}

static void cl_reconnect(void)
{
	do_connect();
	do_handshake();
}

/* a frame on q of length len (any content) with destination da, source
 * sa (NULL: any) */
static bool got_eth_addr(struct sk_buff_head *q, int len, const u8 *da,
			 const u8 *sa)
{
	for (int t = 0; t < 1000; t += 5) {
		sk_buff_t *skb;

		while ((skb = skb_dequeue(q))) {
			bool ok = skb->len == (u32)len + 14 &&
				  ether_addr_equal(skb->data, da) &&
				  (!sa || ether_addr_equal(skb->data + 6, sa));

			skb_free(skb);
			if (ok)
				return true;
		}
		run_ms(5);
	}
	return false;
}

static void send_eth_sa(net_device_t *dev, const u8 *da, const u8 *sa,
			int len, u8 fill)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 14 + 128);
	u8 *p;

	T_ASSERT(skb);
	skb_reserve(skb, 128);
	p = skb_put(skb, (unsigned int)len + 14);
	memcpy(p, da, ETH_ALEN);
	memcpy(p + 6, sa, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	for (int i = 0; i < len; i++)
		p[14 + i] = (u8)(fill + i);
	skb->dev = dev;
	skb->protocol = ETH_P_IP;
	dev->xmit(skb, dev);
}

static const u8 g_gtk2[16] = { 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58,
			       0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f, 0x60 };

/* Dynamic VLANs as hostapd runs them: a VLAN interface of the AP, the
 * station moved onto it (SET_STATION with NL80211_ATTR_STA_VLAN), its
 * unicast and group traffic on the VLAN's net device only, the VLAN's own
 * group key (software: the driver never sees the VLAN), the port control
 * frames at hostapd's AP device; the AP stopping and going down with the
 * VLAN up; the error paths. */
static void t_ap_vlan(void)
{
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	struct wiphy *wiphy = g_lap->hw.wiphy;
	struct ieee80211_sub_if_data *v;
	net_device_t *vd, *bad;
	struct sta_info *sta;
	int opens, eapol, n;

	/* offered for the AP radio, as a software interface type */
	T_ASSERT(wiphy->interface_modes & BIT(NL80211_IFTYPE_AP_VLAN));
	T_ASSERT(wiphy->software_iftypes & BIT(NL80211_IFTYPE_AP_VLAN));
	T_ASSERT(wiphy->flags & WIPHY_FLAG_4ADDR_AP);
	T_ASSERT(wiphy->flags & WIPHY_FLAG_4ADDR_STATION);
	T_ASSERT(c_connected() && bss_sta() && bss_sta()->sdata == g_ap);

	/* a VLAN where no AP runs: its address (the radio's) is the running
	 * client's, which an AP VLAN may not share */
	T_EQ(new_iface(g_dev_b, "wlan1.9", NL80211_IFTYPE_AP_VLAN, -1, &bad), 0);
	T_ASSERT(ether_addr_equal(bad->dev_addr, g_cl_addr));
	T_EQ(dev_up_err(bad), -ENOTUNIQ);
	T_ASSERT(!ieee80211_sdata_running(sdata_of(bad)));
	del_iface(bad);
	/* a VLAN of an address no running AP has: no AP to belong to */
	{
		u8 mac[ETH_ALEN];

		memcpy(mac, g_ap_addr, ETH_ALEN);
		mac[5] ^= 0x40;
		T_EQ(new_iface_mac(g_dev_a, "wlan0.9", NL80211_IFTYPE_AP_VLAN,
				   -1, mac, &bad), 0);
		T_EQ(dev_up_err(bad), -ENOLINK);
		T_ASSERT(!ieee80211_sdata_running(sdata_of(bad)));
		T_ASSERT(!sdata_of(bad)->bss);
		T_EQ(g_lap->open_count, 1);
	}
	/* a VLAN does not change its type */
	{
		struct nlb b;

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_INTERFACE);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)bad->ifindex);
		nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_STATION);
		T_EQ(nl_req(g_hp, &b, NULL, NULL), -EOPNOTSUPP);
	}
	/* the station cannot move to a VLAN that is down, an interface of
	 * another radio (a station interface there) or an unknown one */
	T_EQ(set_sta_vlan(g_cl_addr, bad->ifindex), -ENETDOWN);
	T_EQ(set_sta_vlan(g_cl_addr, g_dev_b->ifindex), -EINVAL);
	T_EQ(set_sta_vlan(g_cl_addr, 4000), -ENODEV);
	del_iface(bad);

	/* a VLAN of the AP: the AP's address, nothing for the driver */
	T_EQ(new_iface(g_dev_a, "wlan0.1", NL80211_IFTYPE_AP_VLAN, -1, &vd), 0);
	v = sdata_of(vd);
	T_EQ(v->vif.type, NL80211_IFTYPE_AP_VLAN);
	T_ASSERT(ether_addr_equal(vd->dev_addr, g_ap_addr));
	T_ASSERT(!v->vif.txq);
	/* down: no station moves onto it */
	T_EQ(set_sta_vlan(g_cl_addr, vd->ifindex), -ENETDOWN);
	opens = g_lap->open_count;
	dev_set_up(vd, true);
	T_ASSERT(ieee80211_sdata_running(v));
	T_EQ(g_lap->open_count, opens + 1);
	T_ASSERT(v->bss == &g_ap->u.ap);
	T_ASSERT(!(v->flags & IEEE80211_SDATA_IN_DRIVER));
	T_ASSERT(netif_carrier_ok(vd));
	T_ASSERT(rcu_access_pointer(v->vif.bss_conf.chanctx_conf) ==
		 rcu_access_pointer(g_ap->vif.bss_conf.chanctx_conf));
	T_EQ(v->control_port_protocol, g_ap->control_port_protocol);
	T_ASSERT(v->control_port_over_nl80211);
	T_ASSERT(!list_empty(&g_ap->u.ap.vlans));

	/* the station moves onto the VLAN */
	T_EQ(set_sta_vlan(g_cl_addr, vd->ifindex), 0);
	sta = bss_sta();
	T_ASSERT(sta && sta->sdata == v);
	T_ASSERT(!sta_info_get(g_ap, g_cl_addr));
	T_ASSERT(sta_info_get(v, g_cl_addr) == sta);
	T_EQ(atomic_read(&g_ap->u.ap.num_mcast_sta), 0);
	T_EQ(atomic_read(&v->u.vlan.num_mcast_sta), 1);
	/* the driver still knows the station on the AP's vif, its pairwise
	 * key stays in the "hardware" */
	T_ASSERT(sta->uploaded);
	T_ASSERT(to_txq_info(sta->sta.txq[0])->txq.vif == &g_ap->vif);
	T_ASSERT(rcu_access_pointer(sta->ptk[0])->flags &
		 KEY_FLAG_UPLOADED_TO_HARDWARE);

	/* unicast both ways: on the VLAN's device, not the AP's */
	skb_queue_purge(&g_rx_a);
	skb_queue_purge(&g_rx_v);
	send_eth(g_dev_b, g_ap_addr, 400, 21);
	T_ASSERT(got_eth(&g_rx_v, 400, 21, g_ap_addr));
	T_EQ(count_eth(&g_rx_a, 400), 0);
	skb_queue_purge(&g_rx_b);
	send_eth(vd, g_cl_addr, 500, 23);
	T_ASSERT(got_eth(&g_rx_b, 500, 23, g_cl_addr));

	/* the VLAN's own group key: software encryption (never given to
	 * the driver), the client knows it under its index */
	new_key(g_hp, vd, NULL, 2, g_gtk2, true);
	T_ASSERT(rcu_access_pointer(v->deflink.default_multicast_key));
	T_ASSERT(!(rcu_access_pointer(v->deflink.default_multicast_key)->flags &
		   KEY_FLAG_UPLOADED_TO_HARDWARE));
	new_key(g_sp, g_dev_b, NULL, 2, g_gtk2, false);
	skb_queue_purge(&g_rx_b);
	send_eth(vd, bcast, 300, 31);
	T_ASSERT(got_eth(&g_rx_b, 300, 31, bcast));
	/* the AP's own group frames have nobody (its station left) */
	send_eth(g_dev_a, bcast, 301, 33);
	T_EQ(count_eth(&g_rx_b, 301), 0);
	/* a group frame of the station: up on the VLAN (and back out to
	 * the VLAN's stations), not on the AP */
	skb_queue_purge(&g_rx_a);
	skb_queue_purge(&g_rx_v);
	send_eth(g_dev_b, bcast, 200, 35);
	T_ASSERT(got_eth(&g_rx_v, 200, 35, bcast));
	T_EQ(count_eth(&g_rx_a, 200), 0);
	/* EAPOL of a VLAN's station: hostapd on the AP's device */
	eapol = g_h.eapol_rx;
	ctrl_port_tx(g_sp, g_dev_b, g_ap_addr, 5);
	g_hs_before = eapol;
	T_ASSERT(wait_cond(c_eapol_at_ap, 2000));
	T_EQ(g_h.last_eapol[4], 5);
	/* the station's information on both devices */
	T_ASSERT(sta_info_get_bss(v, g_cl_addr) == sta);

	/* back to the AP and onto the VLAN again */
	T_EQ(set_sta_vlan(g_cl_addr, g_dev_a->ifindex), 0);
	T_ASSERT(bss_sta()->sdata == g_ap);
	T_EQ(atomic_read(&g_ap->u.ap.num_mcast_sta), 1);
	T_EQ(atomic_read(&v->u.vlan.num_mcast_sta), 0);
	send_eth(g_dev_b, g_ap_addr, 410, 41);
	T_ASSERT(got_eth(&g_rx_a, 410, 41, g_ap_addr));
	T_EQ(set_sta_vlan(g_cl_addr, vd->ifindex), 0);
	T_ASSERT(bss_sta()->sdata == v);

	/* the AP stops: the VLAN loses carrier and the channel, its station
	 * goes, its keys too */
	{
		struct nlb b;

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_STOP_AP);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
		T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
	}
	T_ASSERT(!netif_carrier_ok(vd));
	T_ASSERT(!rcu_access_pointer(v->vif.bss_conf.chanctx_conf));
	T_ASSERT(!bss_sta());
	T_ASSERT(!rcu_access_pointer(v->deflink.default_multicast_key));
	T_ASSERT(ieee80211_sdata_running(v));
	g_h.sta_added = false;
	g_h.sta_assoc = false;
	cl_deauth();
	T_EQ(hapd_start_ap(), 0);
	T_ASSERT(netif_carrier_ok(vd));
	T_ASSERT(rcu_access_pointer(v->vif.bss_conf.chanctx_conf) ==
		 rcu_access_pointer(g_ap->vif.bss_conf.chanctx_conf));
	cl_reconnect();

	/* the VLAN goes down with its station */
	T_EQ(set_sta_vlan(g_cl_addr, vd->ifindex), 0);
	dev_set_up(vd, false);
	T_ASSERT(!ieee80211_sdata_running(v));
	T_ASSERT(!v->bss);
	T_ASSERT(!bss_sta());
	T_ASSERT(list_empty(&g_ap->u.ap.vlans));
	T_EQ(g_lap->open_count, opens);
	g_h.sta_added = false;
	g_h.sta_assoc = false;
	cl_deauth();
	cl_reconnect();

	/* the AP goes down with the VLAN up: the VLAN first */
	dev_set_up(vd, true);
	T_ASSERT(ieee80211_sdata_running(v));
	dev_set_up(g_dev_a, false);
	T_ASSERT(!ieee80211_sdata_running(v));
	T_ASSERT(!(vd->flags & IFF_UP));
	T_ASSERT(!ieee80211_sdata_running(g_ap));
	n = g_lap->open_count;
	T_EQ(n, 0);
	dev_set_up(g_dev_a, true);
	T_EQ(hapd_start_ap(), 0);
	g_h.sta_added = false;
	g_h.sta_assoc = false;
	cl_deauth();
	cl_reconnect();
	del_iface(vd);
	T_ASSERT(c_connected() && bss_sta() && bss_sta()->sdata == g_ap);
}

/* WDS: a 4-address client, hostapd's WDS VLAN for it (on the client's
 * 4-address null frame), 4-address frames both ways, frames of hosts
 * behind each side, group frames to the WDS peer only. */
static void t_wds(void)
{
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const u8 behind_cl[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x99, 0x00, 0x01 };
	static const u8 behind_ap[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x99, 0x00, 0x02 };
	struct ieee80211_sub_if_data *v;
	net_device_t *wd;
	struct sta_info *sta;
	struct nlb b;
	int ev0;

	cl_deauth();
	/* hostapd hears of 4-address frames */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_UNEXPECTED_FRAME); /* registration */
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
	/* the client in 4-address mode: refused for a VLAN-less type */
	T_EQ(set_4addr(g_sp, g_dev_b, NL80211_IFTYPE_STATION, 1), 0);
	T_ASSERT(g_dev_b->ieee80211_ptr->use_4addr);
	T_ASSERT(g_cl->u.mgd.use_4addr);
	ev0 = g_h.unexpected_4addr;
	g_h.sta_added = false;
	g_h.sta_assoc = false;
	cl_reconnect();
	/* the client's 4-address null frame after the association */
	T_ASSERT(g_h.unexpected_4addr > ev0);
	T_ASSERT(ether_addr_equal(g_h.unexpected_4addr_sta, g_cl_addr));
	T_ASSERT(test_sta_flag(bss_sta(), WLAN_STA_4ADDR_EVENT));

	/* hostapd: the station's WDS VLAN */
	T_EQ(new_iface(g_dev_a, "wlan0.sta1", NL80211_IFTYPE_AP_VLAN, 1, &wd), 0);
	v = sdata_of(wd);
	T_ASSERT(wd->ieee80211_ptr->use_4addr);
	dev_set_up(wd, true);
	T_EQ(set_sta_vlan(g_cl_addr, wd->ifindex), 0);
	sta = bss_sta();
	T_ASSERT(sta && sta->sdata == v);
	T_ASSERT(rcu_access_pointer(v->u.vlan.sta) == sta);
	/* a second station could not take it */
	wiphy_lock(g_lap->hw.wiphy);
	T_EQ(ieee80211_set_sta_4addr(g_lap, v, sta), -EBUSY);
	wiphy_unlock(g_lap->hw.wiphy);

	/* 4-address frames, for hosts behind each side */
	skb_queue_purge(&g_rx_b);
	send_eth_sa(wd, behind_cl, behind_ap, 600, 51);
	T_ASSERT(got_eth_addr(&g_rx_b, 600, behind_cl, behind_ap));
	skb_queue_purge(&g_rx_v);
	send_eth_sa(g_dev_b, behind_ap, behind_cl, 610, 53);
	T_ASSERT(got_eth_addr(&g_rx_v, 610, behind_ap, behind_cl));
	/* group frames of the WDS VLAN reach its one peer (unicast) */
	skb_queue_purge(&g_rx_b);
	send_eth(wd, bcast, 320, 55);
	T_ASSERT(got_eth(&g_rx_b, 320, 55, bcast));

	/* a VLAN is re-created, never changed (not even its 4-address
	 * mode) */
	T_EQ(set_4addr(g_hp, wd, NL80211_IFTYPE_AP_VLAN, 0), -EOPNOTSUPP);
	T_ASSERT(rcu_access_pointer(v->u.vlan.sta) == sta);
	T_ASSERT(wd->ieee80211_ptr->use_4addr);
	/* the WDS VLAN goes down: its station with it */
	dev_set_up(wd, false);
	T_ASSERT(!bss_sta());
	T_ASSERT(!rcu_access_pointer(v->u.vlan.sta));
	g_h.sta_added = false;
	g_h.sta_assoc = false;

	/* back: the client in 3-address mode on the AP */
	cl_deauth();
	del_iface(wd);
	T_EQ(set_4addr(g_sp, g_dev_b, NL80211_IFTYPE_STATION, 0), 0);
	T_ASSERT(!g_cl->u.mgd.use_4addr);
	g_h.sta_added = false;
	g_h.sta_assoc = false;
	cl_reconnect();
	data_both_ways(2, 300);
}

/* A monitor interface alone on the client radio: hwsim asks for a monitor
 * vif (WANT_MONITOR_VIF), so the radio's own monitor is an interface of
 * the driver and holds the monitor channel; the radio is awake while the
 * monitor is up and idle again after it. */
static void t_monitor(void)
{
	struct ieee80211_local *l = g_lcl;
	struct ieee80211_sub_if_data *mon_sdata;
	net_device_t *mon;

	T_ASSERT(ieee80211_hw_check(&l->hw, WANT_MONITOR_VIF));
	dev_set_up(g_dev_b, false);
	T_EQ(l->open_count, 0);
	T_EQ(new_iface(g_dev_b, "mon1", NL80211_IFTYPE_MONITOR, -1, &mon), 0);
	dev_set_up(mon, true);
	T_ASSERT(!(l->hw.conf.flags & IEEE80211_CONF_IDLE));
	T_ASSERT(l->hw.conf.flags & IEEE80211_CONF_MONITOR);
	mon_sdata = rcu_access_pointer(l->monitor_sdata);
	T_ASSERT(mon_sdata);
	T_ASSERT(mon_sdata->flags & IEEE80211_SDATA_IN_DRIVER);
	T_ASSERT(rcu_access_pointer(mon_sdata->vif.bss_conf.chanctx_conf));
	T_ASSERT(!list_empty(&l->chanctx_list));
	dev_set_up(mon, false);
	T_ASSERT(!rcu_access_pointer(l->monitor_sdata));
	T_ASSERT(list_empty(&l->chanctx_list));
	T_ASSERT(l->hw.conf.flags & IEEE80211_CONF_IDLE);
	del_iface(mon);
	dev_set_up(g_dev_b, true);
	T_ASSERT(l->hw.conf.flags & IEEE80211_CONF_IDLE);
}

static void t_reconnect(void)
{
	/* a second association with the same AP works */
	int from;

	ev_take(g_sp, 0xff, NULL, 0);
	while (ev_take(g_se, 0xff, NULL, 0))
		;
	from = cb_mark();
	do_connect();
	T_ASSERT(cb_check_connect(from));
	do_handshake();
	data_both_ways(3, 700);
}

static void t_ap_stop(void)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_STOP_AP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
	T_ASSERT(!g_ap->vif.bss_conf.enable_beacon);
	T_ASSERT(!rcu_access_pointer(g_ap->deflink.ap.beacon));
	T_ASSERT(!ap_sta());
	T_ASSERT(!netif_carrier_ok(g_dev_a));
	T_ASSERT(!ieee80211_beacon_get(&g_lap->hw, &g_ap->vif, 0));
	/* the client loses the AP (beacon loss / deauth), in time */
	T_ASSERT(wait_cond(c_disconnected, 8000));
	/* and the AP can start again */
	T_EQ(hapd_start_ap(), 0);
	run_ms(200);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_STOP_AP);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev_a->ifindex);
	T_EQ(nl_req(g_hp, &b, NULL, NULL), 0);
	/* the AP interface down while beaconing is clean too */
	T_EQ(hapd_start_ap(), 0);
	dev_set_up(g_dev_a, false);
	T_ASSERT(!rcu_access_pointer(g_ap->deflink.ap.beacon));
	dev_set_up(g_dev_a, true);
	T_EQ(hapd_start_ap(), 0);
	run_ms(100);
}

/* ===========================================================================
 * Group hwsim-fuzz
 * ======================================================================== */

/* The TIM the AP builds names exactly the AIDs set, for any bitmap. */
static void t_fuzz_tim(void)
{
	struct ieee80211_sub_if_data *sdata = g_ap;
	struct ps_data *ps = &sdata->u.ap.ps;
	int saved = atomic_read(&ps->num_sta_ps);
	u8 saved_tim[sizeof(ps->tim)];

	memcpy(saved_tim, ps->tim, sizeof(saved_tim));
	atomic_set(&ps->num_sta_ps, 1);
	for (int it = 0; it < 20000; it++) {
		u8 want[sizeof(ps->tim)];
		sk_buff_t *skb = dev_alloc_skb(400);
		int nbits = (int)(trand() % 6);
		const struct ieee80211_tim_ie *tim;
		u8 tlen;

		memset(want, 0, sizeof(want));
		for (int i = 0; i < nbits; i++) {
			u16 aid = (u16)(1 + trand() % IEEE80211_MAX_AID);

			want[aid / 8] |= (u8)BIT(aid % 8);
		}
		spin_lock_bh(&g_lap->tim_lock);
		memcpy(ps->tim, want, sizeof(want));
		spin_unlock_bh(&g_lap->tim_lock);
		T_ASSERT(skb);
		ieee80211_ps_beacon_tim(sdata, ps, skb, (trand() & 1) != 0);
		T_EQ(skb->data[0], WLAN_EID_TIM);
		tlen = skb->data[1];
		T_EQ(skb->len, (u32)tlen + 2);
		T_ASSERT(tlen >= 4 && tlen <= 254);
		tim = (void *)(skb->data + 2);
		for (int aid = 1; aid <= IEEE80211_MAX_AID; aid += (it % 7) + 1) {
			bool set = want[aid / 8] & BIT(aid % 8);

			if (ieee80211_check_tim(tim, tlen, (u16)aid, false) != set) {
				T_ASSERT(0);
				break;
			}
		}
		kfree_skb(skb);
	}
	/* random TIM elements through the parser: no out-of-range reads */
	for (int it = 0; it < 100000; it++) {
		u8 buf[260];
		u8 len = (u8)(trand() % 256);

		for (int i = 0; i < len; i++)
			buf[i] = (u8)trand();
		(void)ieee80211_check_tim((void *)buf, len,
					  (u16)(trand() % 2100), false);
	}
	spin_lock_bh(&g_lap->tim_lock);
	memcpy(ps->tim, saved_tim, sizeof(saved_tim));
	spin_unlock_bh(&g_lap->tim_lock);
	atomic_set(&ps->num_sta_ps, saved);
}

/* Random frames from the air at the AP (and random beacons at the client),
 * from known and unknown transmitters: nothing breaks, the BSS still works. */
static void t_fuzz_ap_rx(void)
{
	static const u16 stypes[] = {
		IEEE80211_STYPE_ASSOC_REQ, IEEE80211_STYPE_REASSOC_REQ,
		IEEE80211_STYPE_PROBE_REQ, IEEE80211_STYPE_AUTH,
		IEEE80211_STYPE_DEAUTH, IEEE80211_STYPE_DISASSOC,
		IEEE80211_STYPE_ACTION, IEEE80211_STYPE_BEACON,
	};
	u8 f[600];

	g_h.on = false; /* hostapd ignores the noise */
	for (int it = 0; it < 120000; it++) {
		int len = 10 + (int)(trand() % 300);
		u16 fc;
		struct ieee80211_hdr *h = (void *)f;

		for (int i = 0; i < len; i++)
			f[i] = (u8)trand();
		switch (trand() % 5) {
		case 0:
			fc = IEEE80211_FTYPE_MGMT | stypes[trand() % ARRAY_SIZE(stypes)];
			break;
		case 1:
			fc = IEEE80211_FTYPE_CTL | IEEE80211_STYPE_PSPOLL;
			len = (int)(trand() % 24);
			break;
		case 2:
			fc = IEEE80211_FTYPE_DATA |
			     (trand() & 1 ? IEEE80211_STYPE_QOS_DATA :
					    IEEE80211_STYPE_QOS_NULLFUNC);
			break;
		case 3:
			fc = (u16)trand();
			break;
		default:
			fc = IEEE80211_FTYPE_DATA | IEEE80211_STYPE_NULLFUNC;
			break;
		}
		fc |= (u16)(trand() & (IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS |
				       IEEE80211_FCTL_PM | IEEE80211_FCTL_MOREDATA |
				       IEEE80211_FCTL_MOREFRAGS |
				       IEEE80211_FCTL_PROTECTED));
		if (len >= 2)
			h->frame_control = cpu_to_le16(fc);
		if (len >= 10 && trand() % 2)
			memcpy(h->addr1, g_ap_addr, ETH_ALEN);
		if (len >= 16 && trand() % 2)
			memcpy(h->addr2, g_cl_addr, ETH_ALEN);
		if (len < 10)
			len = 10;
		inject_to_ap(f, len);
		if (it % 256 == 0)
			run_ms(5);
	}
	run_ms(300);
	g_h.on = true;
	/* drop whatever events the noise caused */
	while (ev_take(g_hp, 0xff, NULL, 0))
		;
	T_ASSERT(g_ap->vif.bss_conf.enable_beacon);
	/* the BSS still carries data */
	data_both_ways(3, 500);
}

static void inject_to_client(const u8 *frame, int len)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 64);
	struct ieee80211_rx_status *st;

	T_ASSERT(skb);
	skb_put_data(skb, frame, (unsigned int)len);
	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));
	st->freq = AP_FREQ;
	st->band = NL80211_BAND_2GHZ;
	st->signal = -45;
	st->encoding = RX_ENC_LEGACY;
	ieee80211_rx_irqsafe(&g_lcl->hw, skb);
}

static bool c_cl_rx_drained(void)
{
	return skb_queue_empty(&g_lcl->skb_queue) &&
	       skb_queue_empty(&g_lcl->skb_queue_unreliable);
}

/* Random beacons at the dozing client: other BSSs with random elements,
 * and "our" AP with random TIM elements (the client's TIM check). */
static void t_fuzz_client_beacons(void)
{
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	u8 f[600];

	g_lcl->dynamic_ps_forced_timeout = 0;
	set_power_save(true);
	T_ASSERT(wait_cond(c_cl_dozes, 2000));
	for (int it = 0; it < 60000; it++) {
		int n = bss_head(f, IEEE80211_STYPE_BEACON, bcast);
		bool ours = trand() % 3 == 0;
		struct ieee80211_mgmt *m = (void *)f;

		if (ours) {
			/* a TIM: count, period, bitmap control, random bitmap */
			u8 tl = (u8)(3 + trand() % 252);

			f[n++] = WLAN_EID_TIM;
			f[n++] = (u8)(trand() % 8 ? tl : trand());
			for (int k = 0; k < tl; k++)
				f[n++] = (u8)trand();
			n += bss_tail(f + n);
		} else {
			int extra = (int)(trand() % 200);

			for (int k = 0; k < 6; k++)
				m->bssid[k] = m->sa[k] = (u8)trand();
			m->sa[0] &= 0xfe;
			for (int k = 0; k < extra; k++)
				f[n++] = (u8)trand();
		}
		inject_to_client(f, n);
		if (it % 256 == 0)
			run_ms(5);
	}
	/* the client works through the beacons first (each one goes
	 * through the BSS table, multiple BSSID parsing included), its own
	 * frames' status reports queued behind them */
	T_ASSERT(wait_cond(c_cl_rx_drained, 60000));
	run_ms(300);
	set_power_save(false);
	T_ASSERT(wait_cond(c_cl_awake_at_ap, 2000));
	g_lcl->dynamic_ps_forced_timeout = -1;
	T_ASSERT(c_connected());
	data_both_ways(2, 500);
}

static int want(const char *group)
{
	if (g_argc < 2)
		return 1;
	for (int i = 1; i < g_argc; i++)
		if (!strcmp(g_argv[i], group) || !strcmp(g_argv[i], "all"))
			return 1;
	return 0;
}

/* a group named explicitly (not implied by running everything) */
static int want_named(const char *group)
{
	for (int i = 1; i < g_argc; i++)
		if (!strcmp(g_argv[i], group))
			return 1;
	return 0;
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	bool paged;

	g_argc = argc;
	g_argv = argv;
	paged = want_named("hwsim-paged");
	kshim_init_main();
	h_set_sim_cpu(0);
	workqueue_init();
	T_EQ(wl_alloc_init(), 0);
	T_EQ(wl_sched_init(), 0);
	T_EQ(wl_rcu_init(), 0);
	skb_pool_init();
	genl_init();
	T_EQ(wl_init_cfg80211(), 0);
	T_EQ(wl_init_net80211(), 0);
	skb_queue_head_init(&g_rx_a);
	skb_queue_head_init(&g_rx_b);
	skb_queue_head_init(&g_rx_v);
	/* hwsim-paged: every received frame in a page fragment, the
	 * linear part empty (the driver's paged_rx) */
	if (paged)
		T_EQ(wl_param_set("mac80211_hwsim", "paged_rx", "1"), 0);
	test_case("boot_radios", t_boot_radios);
	test_case("ap_start", t_ap_start);
	test_case("scan", t_scan);
	test_case("connect", t_connect);
	if (want("hwsim-e2e")) {
		test_case("data", t_data);
		test_case("bridge", t_bridge);
		test_case("ps_pspoll", t_ps_pspoll);
		test_case("ps_dtim_group", t_ps_dtim_group);
		test_case("ps_dynamic", t_ps_dynamic);
		test_case("ps_uapsd", t_ps_uapsd);
		test_case("fragmentation", t_fragmentation);
		test_case("ampdu", t_ampdu);
		test_case("probe_client", t_probe_client);
	}
	if (want("hwsim-fuzz")) {
		test_case("fuzz_tim", t_fuzz_tim);
		test_case("fuzz_ap_rx", t_fuzz_ap_rx);
		test_case("fuzz_client_beacons", t_fuzz_client_beacons);
	}
	if (want("hwsim-e2e")) {
		test_case("deauth", t_deauth);
		test_case("reconnect", t_reconnect);
		test_case("ap_vlan", t_ap_vlan);
		test_case("wds", t_wds);
		test_case("ap_stop", t_ap_stop);
		test_case("monitor", t_monitor);
	}
	if (paged) {
		kprintf("  %lld frames received in pieces, %llu reached the "
			"core in pieces\n",
			(long long)atomic64_read(&n80211_stats.rx_paged),
			(unsigned long long)g_rx_nonlinear);
		T_ASSERT(atomic64_read(&n80211_stats.rx_paged) > 1000);
	}
	test_summary_and_exit();
	return 0;
}

/* Host tests of net80211 (host/test-wifi.sh n80211): the SoftMAC stack over
 * the real wireless core (cfg80211/nl80211), generic netlink, skb and
 * cipher code, with a fake SoftMAC driver and a simulated access point
 * on "the air".  Driven through nl80211 the way wpa_supplicant does it:
 * TRIGGER_SCAN, AUTHENTICATE, ASSOCIATE, EAPOL over the control port,
 * NEW_KEY, SET_STATION authorized.
 *
 * Groups (all by default; names after "--" pick):
 *   n80211-core    registration, scan, connect, data both ways (software
 *                  CCMP and GCMP-256, "hardware" CCMP through the fast
 *                  path), replay/duplicate/fragment/A-MSDU handling, GTK
 *                  rekey, TKIP MIC failure report, deauthentication by
 *                  the AP, beacon loss, firmware restart, power save run
 *                  by the driver (when it is allowed), WEP, the A-MSDU
 *                  split reusing the frame, TCP-like segments sent
 *                  without a copy (and with one where something writes
 *                  the payload), page fragments kept for an SG driver
 *   n80211-rc      rate control (minstrel_ht) convergence and range
 *   n80211-agg     A-MPDU transmit sessions: ADDBA accepted/refused/
 *                  unanswered, driver-delayed start, DELBA from the peer,
 *                  stop by the driver, inactivity timeout, firmware
 *                  restart and station removal during a session, the
 *                  minstrel_ht trigger, BlockAck request after a missed
 *                  BlockAck, ADDBA response fuzzing; the end of a
 *                  receive session with its station
 *   n80211-nl      the receive tests with every frame in pieces (a
 *                  linear head cut anywhere, page fragments, a
 *                  frag_list): CCMP/GCMP/TKIP/WEP software decryption,
 *                  "hardware"-decrypted frames through the fast path,
 *                  reassembly, A-MSDU split sharing the pages, injection
 *                  attacks, the receive fuzzer
 *   n80211-fuzz    received-frame fuzzer, element parser fuzzer,
 *                  radiotap iterator fuzzer
 *   n80211-perf    receive and transmit throughput (frames per second)
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "n80211test"
#include "kernel/net/net80211/ieee80211_i.h"
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/nl80211_int.h"
#include "hnet.h"

void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
void cfg80211_reg_run_pending(void);
bool cfg80211_reg_check_pending(void);
void cfg80211_reg_check_expire(void);
int reg_set_rd_user(const struct ieee80211_regdomain *rd);
int regulatory_hint_user(const char *alpha2,
			 enum nl80211_user_reg_hint_type user_reg_hint_type);
static int g_argc;
static char **g_argv;

static u32 g_seed = 777;
static u32 trand(void)
{
	g_seed = g_seed * 1103515245u + 12345u;
	return g_seed >> 8;
}

/* ===========================================================================
 * The network core's side (what hnet.c does not fake)
 * ======================================================================== */

static struct sk_buff_head g_netif_rx; /* frames the stack delivered */
static int g_netif_count;
static bool g_netif_keep = true;
volatile int packet_sockets_active;

void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype)
{
	(void)skb;
	(void)ethertype;
}

int netif_receive_skb(sk_buff_t *skb)
{
	g_netif_count++;
	if (g_netif_keep && skb_queue_len(&g_netif_rx) < 4096)
		skb_queue_tail(&g_netif_rx, skb);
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

static int g_queue_stops;
void netif_stop_queue(net_device_t *dev)
{
	(void)dev;
	g_queue_stops++;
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
 * The nl80211 client (the requests wpa_supplicant makes)
 * ======================================================================== */

struct nlb {
	u8 buf[8192];
	u32 len;
	struct nlmsghdr *cur;
};

static u32 g_seq = 1;
static u16 g_nl80211_id;
static u32 g_grp_scan, g_grp_mlme;
static u32 g_port, g_events;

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

static u8 g_rx[65536 + 64];

/* events that arrived on the request socket while waiting for an ack */
#define EVQ 64
static u8 g_evq[EVQ][2048];
static int g_evq_n;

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
			if (nlh->nlmsg_seq != seq) {
				/* an event for the owner socket: keep it */
				if (port == g_port && g_evq_n < EVQ &&
				    nlh->nlmsg_len <= sizeof(g_evq[0]))
					memcpy(g_evq[g_evq_n++], nlh,
					       nlh->nlmsg_len);
				continue;
			}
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

static void resolve_family(u32 port)
{
	struct nlb b;

	nlb_start(&b, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
	nlb_put(&b, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	T_EQ(nl_req(port, &b, resolve_cb, NULL), 0);
	T_ASSERT(g_nl80211_id >= GENL_MIN_ID);
	T_ASSERT(g_grp_scan && g_grp_mlme);
}

/* ===========================================================================
 * The fake SoftMAC driver and the air
 * ======================================================================== */

#define AP_CHAN 6
#define AP_FREQ 2437
static const u8 g_ap[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0xaa };
static const u8 g_host[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0xbb };
static const u8 g_sta_perm[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x01 };
static const char g_ssid[] = "likeos-test";

static struct ieee80211_channel fsm_ch2[13];
static struct ieee80211_channel fsm_ch5[4];
static struct ieee80211_rate fsm_rates[] = {
	{ .bitrate = 10, .hw_value = 0, .flags = 0 },
	{ .bitrate = 20, .hw_value = 1, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55, .hw_value = 2, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .hw_value = 3, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60, .hw_value = 4 },
	{ .bitrate = 90, .hw_value = 5 },
	{ .bitrate = 120, .hw_value = 6 },
	{ .bitrate = 180, .hw_value = 7 },
	{ .bitrate = 240, .hw_value = 8 },
	{ .bitrate = 360, .hw_value = 9 },
	{ .bitrate = 480, .hw_value = 10 },
	{ .bitrate = 540, .hw_value = 11 },
};
static struct ieee80211_supported_band fsm_b2, fsm_b5;

struct fsm {
	struct ieee80211_hw *hw;
	bool hw_crypto; /* set_key accepts CCMP: the "hardware" does it */
	bool perf; /* frames to the driver are dropped right away */
	int starts, stops, add_ifs, rem_ifs, configs, set_keys, del_keys;
	int sta_states[5]; /* transitions into NONE..AUTHORIZED (+NOTEXIST) */
	int chanctx_add, chanctx_assign, tx_frames, bss_changes;
	int cur_freq;
	struct ieee80211_vif *vif;
	/* A-MPDU transmit sessions (group n80211-agg) */
	bool agg; /* TX_START accepted */
	int agg_start_ret; /* 0, TX_START_IMMEDIATE or TX_START_DELAY_ADDBA */
	int agg_act[8]; /* ampdu_action calls per action */
	u16 agg_start_ssn, agg_oper_buf;
	bool agg_oper_amsdu;
	/* receive sessions: the driver finds the station by its own pointer
	 * (which .sta_pre_rcu_remove clears, as in iwlwifi) and hands on
	 * the frame it still holds when the session ends */
	bool rx_agg; /* RX_START accepted */
	struct ieee80211_sta *drv_sta; /* the station the driver can find */
	struct sk_buff *held;
	int rx_released, agg_late; /* sessions ended after the station */
	/* QoS data frames the driver got: with/without the A-MPDU flag */
	int qos_tx, qos_ampdu_tx;
	u16 qos_last_sn;
	bool qos_last_ampdu;
	u16 qos_min_ampdu_sn; /* lowest sequence number sent as A-MPDU */
	bool fail_ampdu_next; /* report the next A-MPDU frame as unacked */
	/* power save offload: BSS_CHANGED_PS reports and the last value */
	int ps_changes;
	bool ps_last;
	/* the data area of the last frame the driver got, and frames it
	 * got in pieces (a driver with NETIF_F_SG) */
	const u8 *last_tx_head;
	int tx_nonlinear;
	/* BSS_CHANGED_ARP_FILTER reports: the list and state they carried */
	int arp_changes;
	int arp_cnt;
	bool arp_assoc;
	__be32 arp_list[IEEE80211_BSS_ARP_ADDR_LIST_LEN];
	int assoc_reports; /* BSS_CHANGED_ASSOC */
	bool assoc_with_arp; /* ... with BSS_CHANGED_ARP_FILTER */
	/* idle: config() calls with CONF_CHANGE_IDLE, channel changes the
	 * radio got while idle (outside the first configuration), the
	 * BSS_CHANGED_IDLE reports and the vif's last idle state */
	int idle_changes, tuned_idle, bss_idle_changes;
	bool cfg_idle;
};
static struct fsm g_fsm;
static struct sk_buff_head g_air; /* frames the driver "sent" */

static void fsm_tx(struct ieee80211_hw *hw, struct ieee80211_tx_control *control,
		   struct sk_buff *skb)
{
	(void)hw;
	(void)control;
	g_fsm.tx_frames++;
	if (skb->len >= 24 &&
	    ieee80211_is_data_present(((struct ieee80211_hdr *)skb->data)->frame_control))
		g_fsm.last_tx_head = skb->head;
	if (skb_is_nonlinear(skb)) {
		/* the "hardware" gathers the pieces (the simulated AP reads
		 * one buffer) */
		g_fsm.tx_nonlinear++;
		T_EQ(skb_linearize(skb), 0);
	}
	if (skb->len >= 26 &&
	    ieee80211_is_data_qos(((struct ieee80211_hdr *)skb->data)->frame_control)) {
		struct ieee80211_hdr *h = (void *)skb->data;
		bool ampdu = IEEE80211_SKB_CB(skb)->flags & IEEE80211_TX_CTL_AMPDU;
		u16 sn = (u16)(le16_to_cpu(h->seq_ctrl) >> 4);

		g_fsm.qos_tx++;
		g_fsm.qos_last_sn = sn;
		g_fsm.qos_last_ampdu = ampdu;
		if (ampdu) {
			if (!g_fsm.qos_ampdu_tx ||
			    ieee80211_sn_less(sn, g_fsm.qos_min_ampdu_sn))
				g_fsm.qos_min_ampdu_sn = sn;
			g_fsm.qos_ampdu_tx++;
		}
	}
	if (g_fsm.perf) {
		ieee80211_free_txskb(g_fsm.hw, skb);
		return;
	}
	/* the channel it went out on (the radio may move before the AP
	 * looks at it) */
	skb->hash = (u32)g_fsm.cur_freq;
	skb_queue_tail(&g_air, skb);
}

static int fsm_start(struct ieee80211_hw *hw)
{
	(void)hw;
	g_fsm.starts++;
	return 0;
}

static void fsm_stop(struct ieee80211_hw *hw, bool suspend)
{
	(void)hw;
	(void)suspend;
	g_fsm.stops++;
}

static int fsm_add_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	(void)hw;
	g_fsm.add_ifs++;
	g_fsm.vif = vif;
	return 0;
}

static void fsm_remove_interface(struct ieee80211_hw *hw,
				 struct ieee80211_vif *vif)
{
	(void)hw;
	(void)vif;
	g_fsm.rem_ifs++;
}

/* the channels the radio was tuned to (config CHANGE_CHANNEL), when */
static struct {
	int freq[512];
	unsigned long at[512];
	int n;
} g_tune;

static int fsm_config(struct ieee80211_hw *hw, int radio_idx, u32 changed)
{
	(void)radio_idx;
	g_fsm.configs++;
	if (changed & IEEE80211_CONF_CHANGE_IDLE)
		g_fsm.idle_changes++;
	/* a radio tunes only when it is awake (the first configuration
	 * carries everything at once) */
	if ((changed & IEEE80211_CONF_CHANGE_CHANNEL) &&
	    !(changed & IEEE80211_CONF_CHANGE_IDLE) &&
	    (hw->conf.flags & IEEE80211_CONF_IDLE))
		g_fsm.tuned_idle++;
	if ((changed & IEEE80211_CONF_CHANGE_CHANNEL) && hw->conf.chandef.chan) {
		g_fsm.cur_freq = (int)hw->conf.chandef.chan->center_freq;
		if (g_tune.n < (int)ARRAY_SIZE(g_tune.freq)) {
			g_tune.freq[g_tune.n] = g_fsm.cur_freq;
			g_tune.at[g_tune.n] = jiffies;
			g_tune.n++;
		}
	}
	return 0;
}

static void fsm_configure_filter(struct ieee80211_hw *hw, unsigned int changed,
				 unsigned int *total, u64 multicast)
{
	(void)hw;
	(void)changed;
	(void)multicast;
	*total &= FIF_ALLMULTI | FIF_BCN_PRBRESP_PROMISC | FIF_PROBE_REQ |
		  FIF_OTHER_BSS | FIF_CONTROL | FIF_PSPOLL;
}

static void fsm_bss_info_changed(struct ieee80211_hw *hw,
				 struct ieee80211_vif *vif,
				 struct ieee80211_bss_conf *info, u64 changed)
{
	(void)hw;
	(void)info;
	g_fsm.bss_changes++;
	if (changed & BSS_CHANGED_ARP_FILTER) {
		g_fsm.arp_changes++;
		g_fsm.arp_cnt = vif->cfg.arp_addr_cnt;
		g_fsm.arp_assoc = vif->cfg.assoc;
		memcpy(g_fsm.arp_list, vif->cfg.arp_addr_list,
		       sizeof(g_fsm.arp_list));
	}
	if (changed & BSS_CHANGED_ASSOC) {
		g_fsm.assoc_reports++;
		g_fsm.assoc_with_arp = !!(changed & BSS_CHANGED_ARP_FILTER);
	}
	if (changed & BSS_CHANGED_PS) {
		g_fsm.ps_changes++;
		g_fsm.ps_last = vif->cfg.ps;
	}
	if (changed & BSS_CHANGED_IDLE) {
		g_fsm.bss_idle_changes++;
		g_fsm.cfg_idle = vif->cfg.idle;
	}
}

static int fsm_sta_state(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 struct ieee80211_sta *sta,
			 enum ieee80211_sta_state old_state,
			 enum ieee80211_sta_state new_state)
{
	(void)hw;
	(void)vif;
	if (new_state <= IEEE80211_STA_AUTHORIZED)
		g_fsm.sta_states[new_state]++;
	if (old_state == IEEE80211_STA_NOTEXIST)
		g_fsm.drv_sta = sta;
	return 0;
}

static void fsm_sta_pre_rcu_remove(struct ieee80211_hw *hw,
				   struct ieee80211_vif *vif,
				   struct ieee80211_sta *sta)
{
	(void)hw;
	(void)vif;
	if (g_fsm.drv_sta == sta)
		g_fsm.drv_sta = NULL;
}

static int fsm_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
		       struct ieee80211_vif *vif, struct ieee80211_sta *sta,
		       struct ieee80211_key_conf *key)
{
	(void)hw;
	(void)vif;
	(void)sta;
	if (!g_fsm.hw_crypto || key->cipher != WLAN_CIPHER_SUITE_CCMP)
		return -EOPNOTSUPP;
	if (cmd == SET_KEY)
		g_fsm.set_keys++;
	else
		g_fsm.del_keys++;
	key->hw_key_idx = (u8)key->keyidx;
	return 0;
}

static void fsm_flush(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		      u32 queues, bool drop)
{
	(void)hw;
	(void)vif;
	(void)queues;
	(void)drop;
}

static int fsm_ampdu_action(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			    struct ieee80211_ampdu_params *params)
{
	(void)hw;
	if (params->action < ARRAY_SIZE(g_fsm.agg_act))
		g_fsm.agg_act[params->action]++;
	if (params->action != IEEE80211_AMPDU_RX_START &&
	    params->action != IEEE80211_AMPDU_TX_START &&
	    g_fsm.drv_sta != params->sta)
		g_fsm.agg_late++;
	switch (params->action) {
	case IEEE80211_AMPDU_RX_START:
		return g_fsm.rx_agg ? 0 : -EOPNOTSUPP;
	case IEEE80211_AMPDU_RX_STOP:
		if (!g_fsm.held)
			return 0;
		if (g_fsm.drv_sta == params->sta) {
			ieee80211_rx_napi(hw, params->sta, g_fsm.held, NULL);
			g_fsm.rx_released++;
		} else {
			skb_free(g_fsm.held);
		}
		g_fsm.held = NULL;
		return 0;
	case IEEE80211_AMPDU_TX_START:
		if (!g_fsm.agg)
			return -EOPNOTSUPP;
		g_fsm.agg_start_ssn = params->ssn;
		return g_fsm.agg_start_ret;
	case IEEE80211_AMPDU_TX_OPERATIONAL:
		g_fsm.agg_oper_buf = params->buf_size;
		g_fsm.agg_oper_amsdu = params->amsdu;
		return 0;
	case IEEE80211_AMPDU_TX_STOP_CONT:
		/* the queue is clean at once (as iwlwifi when nothing is in
		 * flight) */
		ieee80211_stop_tx_ba_cb_irqsafe(vif, params->sta->addr,
						params->tid);
		return 0;
	case IEEE80211_AMPDU_TX_STOP_FLUSH:
	case IEEE80211_AMPDU_TX_STOP_FLUSH_CONT:
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

static int fsm_add_chanctx(struct ieee80211_hw *hw,
			   struct ieee80211_chanctx_conf *ctx)
{
	g_fsm.chanctx_add++;
	return ieee80211_emulate_add_chanctx(hw, ctx);
}

static const struct ieee80211_ops fsm_ops = {
	.tx = fsm_tx,
	.wake_tx_queue = ieee80211_handle_wake_tx_queue,
	.start = fsm_start,
	.stop = fsm_stop,
	.add_interface = fsm_add_interface,
	.remove_interface = fsm_remove_interface,
	.config = fsm_config,
	.configure_filter = fsm_configure_filter,
	.bss_info_changed = fsm_bss_info_changed,
	.sta_state = fsm_sta_state,
	.sta_pre_rcu_remove = fsm_sta_pre_rcu_remove,
	.set_key = fsm_set_key,
	.flush = fsm_flush,
	.ampdu_action = fsm_ampdu_action,
	.add_chanctx = ieee80211_emulate_add_chanctx,
	.remove_chanctx = ieee80211_emulate_remove_chanctx,
	.change_chanctx = ieee80211_emulate_change_chanctx,
};

static struct ieee80211_ops fsm_ops_rt; /* fsm_ops with our add_chanctx */

static void fsm_setup_bands(void)
{
	for (int i = 0; i < 13; i++) {
		fsm_ch2[i].band = NL80211_BAND_2GHZ;
		fsm_ch2[i].center_freq = (u32)(2412 + 5 * i);
		fsm_ch2[i].hw_value = (u16)(i + 1);
		fsm_ch2[i].max_power = 20;
	}
	fsm_b2.band = NL80211_BAND_2GHZ;
	fsm_b2.channels = fsm_ch2;
	fsm_b2.n_channels = 13;
	fsm_b2.bitrates = fsm_rates;
	fsm_b2.n_bitrates = ARRAY_SIZE(fsm_rates);
	fsm_b2.ht_cap.ht_supported = true;
	fsm_b2.ht_cap.cap = IEEE80211_HT_CAP_SGI_20 |
			    IEEE80211_HT_CAP_SUP_WIDTH_20_40 |
			    IEEE80211_HT_CAP_SGI_40;
	fsm_b2.ht_cap.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K;
	fsm_b2.ht_cap.mcs.rx_mask[0] = 0xff;
	fsm_b2.ht_cap.mcs.rx_mask[1] = 0xff;
	fsm_b2.ht_cap.mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
	for (int i = 0; i < 4; i++) {
		fsm_ch5[i].band = NL80211_BAND_5GHZ;
		fsm_ch5[i].center_freq = (u32)(5180 + 20 * i);
		fsm_ch5[i].hw_value = (u16)(36 + 4 * i);
		fsm_ch5[i].max_power = 20;
	}
	fsm_b5.band = NL80211_BAND_5GHZ;
	fsm_b5.channels = fsm_ch5;
	fsm_b5.n_channels = 4;
	fsm_b5.bitrates = fsm_rates + 4;
	fsm_b5.n_bitrates = 8;
	fsm_b5.ht_cap = fsm_b2.ht_cap;
	fsm_b5.vht_cap.vht_supported = true;
	fsm_b5.vht_cap.cap = IEEE80211_VHT_CAP_SHORT_GI_80;
	fsm_b5.vht_cap.vht_mcs.rx_mcs_map = cpu_to_le16(0xfffa);
	fsm_b5.vht_cap.vht_mcs.tx_mcs_map = cpu_to_le16(0xfffa);
}

static struct ieee80211_local *g_local;
static struct ieee80211_sub_if_data *g_sdata;
static net_device_t *g_dev;

static void fsm_create(void)
{
	struct ieee80211_hw *hw;

	fsm_setup_bands();
	fsm_ops_rt = fsm_ops;
	hw = ieee80211_alloc_hw(0, &fsm_ops);
	T_ASSERT(hw);
	g_fsm.hw = hw;
	SET_IEEE80211_PERM_ADDR(hw, (u8 *)g_sta_perm);
	hw->wiphy->bands[NL80211_BAND_2GHZ] = &fsm_b2;
	hw->wiphy->bands[NL80211_BAND_5GHZ] = &fsm_b5;
	hw->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	hw->queues = 4;
	hw->max_rates = 4;
	hw->max_rate_tries = 7;
	ieee80211_hw_set(hw, SIGNAL_DBM);
	ieee80211_hw_set(hw, REPORTS_TX_ACK_STATUS);
	ieee80211_hw_set(hw, AMPDU_AGGREGATION);
	/* reorders in "hardware" (as iwlwifi): the fast RX path applies */
	ieee80211_hw_set(hw, SUPPORTS_REORDERING_BUFFER);
	ieee80211_hw_set(hw, MFP_CAPABLE);
	/* transmit sessions only in group n80211-agg (it clears this) */
	ieee80211_hw_set(hw, TX_AMPDU_SETUP_IN_HW);
	T_EQ(ieee80211_register_hw(hw), 0);
	g_local = hw_to_local(hw);
	T_ASSERT(!list_empty(&g_local->interfaces));
	g_sdata = list_first_entry(&g_local->interfaces,
				   struct ieee80211_sub_if_data, list);
	g_dev = g_sdata->dev;
	T_ASSERT(g_dev);
	T_ASSERT(!strncmp(g_dev->name, "wlan", 4));
}

static void dev_up(void)
{
	rtnl_lock();
	T_EQ(dev_change_flags(g_dev, IFF_UP), 0);
	rtnl_unlock();
}

/* ---- the simulated access point ---- */

struct sim_ap {
	bool on; /* answers and beacons */
	bool beacons;
	bool ack; /* acknowledges frames sent to it */
	u16 seq;
	int auths, assocs, data_rx, eapol_rx, deauth_rx, nullfunc_rx, probes;
	u32 cipher; /* pairwise cipher in use, 0 none */
	u8 ptk[32];
	int ptk_len;
	struct crypto_ccm_ctx ccm;
	struct crypto_gcm_ctx gcm;
	u64 tx_pn, rx_pn_last;
	u8 gtk[16];
	struct crypto_ccm_ctx gccm;
	int gtk_idx;
	u64 gtk_pn;
	u8 last_payload[2048];
	int last_payload_len;
	unsigned long last_beacon;
	bool hw_crypto_tx; /* the fake driver encrypts the STA's frames */
	/* BlockAck: ADDBA requests seen and how to answer them */
	int addba_req, delba_rx, bar_rx;
	u8 addba_token, addba_tid;
	u16 addba_ssn, addba_buf, addba_timeout;
	bool addba_answer; /* respond at all */
	u16 addba_status, addba_resp_buf, addba_resp_timeout;
	bool addba_resp_amsdu;
	u16 delba_params, delba_reason, bar_ssn;
};
static struct sim_ap g_apsim;

static int hdr_len_of(const u8 *f)
{
	return (int)ieee80211_hdrlen(((const struct ieee80211_hdr *)f)->frame_control);
}

static u8 *put_ie(u8 *p, u8 id, const void *data, u8 len)
{
	*p++ = id;
	*p++ = len;
	memcpy(p, data, len);
	return p + len;
}

/* the BSS's elements (beacon, probe and association responses) */
static int ap_ies(u8 *p0, bool assoc_resp)
{
	static const u8 rates[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
	static const u8 xrates[] = { 0x30, 0x48, 0x60, 0x6c };
	static const u8 rsn[] = { 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				  0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f,
				  0xac, 0x02, 0x00, 0x00 };
	static const u8 wmm[] = { 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01, 0x80, 0x00,
				  0x03, 0xa4, 0x00, 0x00, 0x27, 0xa4, 0x00, 0x00,
				  0x42, 0x43, 0x5e, 0x00, 0x62, 0x32, 0x2f, 0x00 };
	struct ieee80211_ht_cap htc = {};
	struct ieee80211_ht_operation hto = {};
	u8 *p = p0;
	u8 ch = AP_CHAN;

	if (!assoc_resp)
		p = put_ie(p, WLAN_EID_SSID, g_ssid, (u8)strlen(g_ssid));
	p = put_ie(p, WLAN_EID_SUPP_RATES, rates, sizeof(rates));
	if (!assoc_resp)
		p = put_ie(p, WLAN_EID_DS_PARAMS, &ch, 1);
	p = put_ie(p, WLAN_EID_EXT_SUPP_RATES, xrates, sizeof(xrates));
	if (!assoc_resp)
		p = put_ie(p, WLAN_EID_RSN, rsn, sizeof(rsn));
	htc.cap_info = cpu_to_le16(IEEE80211_HT_CAP_SGI_20);
	htc.ampdu_params_info = IEEE80211_HT_MAX_AMPDU_64K;
	htc.mcs.rx_mask[0] = 0xff;
	htc.mcs.rx_mask[1] = 0xff;
	htc.mcs.tx_params = IEEE80211_HT_MCS_TX_DEFINED;
	p = put_ie(p, WLAN_EID_HT_CAPABILITY, &htc, sizeof(htc));
	hto.primary_chan = AP_CHAN;
	p = put_ie(p, WLAN_EID_HT_OPERATION, &hto, sizeof(hto));
	p = put_ie(p, WLAN_EID_VENDOR_SPECIFIC, wmm, sizeof(wmm));
	return (int)(p - p0);
}

/* ---- received frames in pieces (group n80211-nl) ----
 * With g_rx_nl set, every frame the driver hands over is non-linear as a
 * driver with page buffers makes it (skb_add_rx_frag): a linear head cut
 * at a random place -- empty, inside the 802.11 header, after it -- the
 * rest in up to four page fragments (two of them may share a page) and,
 * now and then, a frag_list of one or two skbs.  The pages are the
 * compat layer's (page-use registered); each costs its page in truesize,
 * a piece in a shared page its size. */
static bool g_rx_nl;
static u64 g_rx_nl_frames;
static u32 g_nl_seed = 99;

static u32 nl_rand(u32 n)
{
	g_nl_seed ^= g_nl_seed << 13;
	g_nl_seed ^= g_nl_seed >> 17;
	g_nl_seed ^= g_nl_seed << 5;
	return n ? g_nl_seed % n : 0;
}

/* `n' bytes of `src' as page fragments of skb; false without memory */
static bool nl_add_frags(sk_buff_t *skb, const u8 *src, u32 n, int maxfrags)
{
	int nf = 1 + (int)nl_rand((u32)maxfrags);

	while (n) {
		int i = skb_shinfo(skb)->nr_frags;
		u32 k = nf > 1 ? 1 + nl_rand(n) : n, off;
		struct page *pg;

		if (k > PAGE_SIZE)
			k = PAGE_SIZE;
		if (i >= MAX_SKB_FRAGS)
			return false;
		/* sometimes the next piece goes into the previous one's page */
		if (i > 0 && nl_rand(4) == 0) {
			skb_frag_t *prev = &skb_shinfo(skb)->frags[i - 1];
			u32 end = skb_frag_off(prev) + skb_frag_size(prev);

			if (end + k <= PAGE_SIZE) {
				pg = skb_frag_page(prev);
				get_page(pg);
				memcpy((u8 *)page_address(pg) + end, src, k);
				skb_add_rx_frag(skb, i, pg, (int)end, (int)k, k);
				src += k;
				n -= k;
				nf--;
				continue;
			}
		}
		pg = dev_alloc_page();
		if (!pg)
			return false;
		off = nl_rand(PAGE_SIZE - k + 1);
		memcpy((u8 *)page_address(pg) + off, src, k);
		skb_add_rx_frag(skb, i, pg, (int)off, (int)k, PAGE_SIZE);
		src += k;
		n -= k;
		nf--;
	}
	return true;
}

/* the frame as the driver hands it over: linear, or in pieces */
static sk_buff_t *rx_skb_of(const u8 *frame, int len)
{
	u32 head, rest, list = 0;
	sk_buff_t *skb;

	if (!g_rx_nl) {
		skb = dev_alloc_skb((unsigned int)len + 64);
		T_ASSERT(skb);
		skb_put_data(skb, frame, (unsigned int)len);
		return skb;
	}
	head = nl_rand((u32)len + 1);
	if (head > 40 && nl_rand(2))
		head = nl_rand(41); /* mostly short heads: headers split */
	rest = (u32)len - head;
	if (rest > 1 && nl_rand(4) == 0)
		list = 1 + nl_rand(rest); /* the tail on a frag_list */
	skb = dev_alloc_skb(head + 64);
	T_ASSERT(skb);
	skb_put_data(skb, frame, head);
	T_ASSERT(rest - list == 0 ||
		 nl_add_frags(skb, frame + head, rest - list, 4));
	if (list) {
		const u8 *p = frame + len - list;
		struct sk_buff **tail = &skb_shinfo(skb)->frag_list;
		int members = list > 1 && nl_rand(2) ? 2 : 1;

		for (int m = 0; m < members; m++) {
			u32 mlen = m == members - 1 ? list : 1 + nl_rand(list - 1);
			u32 mh = nl_rand(mlen + 1);
			sk_buff_t *ms = dev_alloc_skb(mh + 64);

			T_ASSERT(ms);
			skb_put_data(ms, p, mh);
			T_ASSERT(mlen - mh == 0 ||
				 nl_add_frags(ms, p + mh, mlen - mh, 2));
			*tail = ms;
			tail = &ms->next;
			skb->len += mlen;
			skb->data_len += mlen;
			skb->truesize += ms->truesize;
			p += mlen;
			list -= mlen;
		}
	}
	g_rx_nl_frames++;
	return skb;
}

static sk_buff_t *sta_rx_skb(const u8 *frame, int len, int freq, u32 flags)
{
	sk_buff_t *skb = rx_skb_of(frame, len);
	struct ieee80211_rx_status *st;

	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));
	st->freq = (u16)freq;
	st->band = freq > 5000 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st->signal = -40;
	st->encoding = RX_ENC_LEGACY;
	st->rate_idx = freq > 5000 ? 0 : 4;
	st->flag = flags;
	return skb;
}

static void sta_rx_raw(const u8 *frame, int len, int freq, u32 flags)
{
	ieee80211_rx_napi(g_fsm.hw, NULL, sta_rx_skb(frame, len, freq, flags),
			  NULL);
}

static void ap_send_mgmt(u16 stype, const u8 *da, const u8 *body, int blen)
{
	u8 f[1024];
	struct ieee80211_hdr_3addr *h = (void *)f;

	memset(f, 0, 24);
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | stype);
	memcpy(h->addr1, da, ETH_ALEN);
	memcpy(h->addr2, g_ap, ETH_ALEN);
	memcpy(h->addr3, g_ap, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16((u16)(g_apsim.seq++ << 4));
	memcpy(f + 24, body, (size_t)blen);
	sta_rx_raw(f, 24 + blen, AP_FREQ, 0);
}

static void ap_beacon(bool probe_resp, const u8 *da)
{
	u8 body[512];
	int n = 12;

	memset(body, 0, 12);
	put_unaligned_le64(jiffies * 1000ULL, body);
	put_unaligned_le16(100, body + 8); /* beacon interval */
	put_unaligned_le16(WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_PRIVACY |
				   WLAN_CAPABILITY_SHORT_SLOT_TIME,
			   body + 10);
	n += ap_ies(body + 12, false);
	if (!probe_resp) {
		/* TIM: DTIM count 0, period 1 */
		u8 tim[4] = { 0, 1, 0, 0 };
		u8 *p = body + n;

		p = put_ie(p, WLAN_EID_TIM, tim, sizeof(tim));
		n = (int)(p - body);
	}
	ap_send_mgmt(probe_resp ? IEEE80211_STYPE_PROBE_RESP :
				  IEEE80211_STYPE_BEACON,
		     probe_resp ? da : (const u8 *)"\xff\xff\xff\xff\xff\xff",
		     body, n);
}

/* An 802.11 data frame from the AP (FromDS) to `da' with an IPv4-like
 * payload; encrypted with the pairwise/group key when set. */
static int ap_build_data(u8 *f, const u8 *da, const u8 *payload, int plen,
			 bool encrypt, u16 seq, u8 tid, bool amsdu,
			 bool more_frags, u8 frag, bool retry, u64 *pn_out,
			 bool group)
{
	struct ieee80211_qos_hdr *h = (void *)f;
	int hl = (int)sizeof(*h);
	u8 *pos = f + hl;
	u64 pn;

	memset(f, 0, (size_t)hl);
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
				       IEEE80211_STYPE_QOS_DATA |
				       IEEE80211_FCTL_FROMDS);
	if (more_frags)
		h->frame_control |= cpu_to_le16(IEEE80211_FCTL_MOREFRAGS);
	if (retry)
		h->frame_control |= cpu_to_le16(IEEE80211_FCTL_RETRY);
	memcpy(h->addr1, da, ETH_ALEN);
	memcpy(h->addr2, g_ap, ETH_ALEN);
	memcpy(h->addr3, g_host, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16((u16)((seq << 4) | frag));
	h->qos_ctrl = cpu_to_le16(tid | (amsdu ? IEEE80211_QOS_CTL_A_MSDU_PRESENT : 0));
	if (encrypt) {
		h->frame_control |= cpu_to_le16(IEEE80211_FCTL_PROTECTED);
		pn = group ? ++g_apsim.gtk_pn : ++g_apsim.tx_pn;
		if (pn_out)
			*pn_out = pn;
		pos[0] = (u8)pn;
		pos[1] = (u8)(pn >> 8);
		pos[2] = 0;
		pos[3] = (u8)(0x20 | ((group ? g_apsim.gtk_idx : 0) << 6));
		pos[4] = (u8)(pn >> 16);
		pos[5] = (u8)(pn >> 24);
		pos[6] = (u8)(pn >> 32);
		pos[7] = (u8)(pn >> 40);
		pos += 8;
	}
	memcpy(pos, payload, (size_t)plen);
	if (encrypt) {
		u8 aad[CRYPTO80211_AAD_MAX], nonce[16];
		size_t aad_len = crypto80211_ccmp_aad(f, (size_t)hl, 0, aad);
		u64 p = group ? g_apsim.gtk_pn : g_apsim.tx_pn;

		if (!group && g_apsim.cipher == WLAN_CIPHER_SUITE_GCMP_256) {
			T_EQ(crypto80211_gcmp_nonce(f, (size_t)hl, p, nonce), 0);
			T_EQ(crypto_gcm_encrypt(&g_apsim.gcm, nonce, 12, aad,
						aad_len, pos, (size_t)plen,
						pos + plen), 0);
			return hl + 8 + plen + 16;
		}
		T_EQ(crypto80211_ccmp_nonce(f, (size_t)hl, p, nonce), 0);
		T_EQ(crypto_ccm_encrypt(group ? &g_apsim.gccm : &g_apsim.ccm,
					nonce, 13, aad, aad_len, pos,
					(size_t)plen, pos + plen), 0);
		return hl + 8 + plen + 8;
	}
	return hl + plen;
}

static int mk_ip_payload(u8 *p, int len, u8 fill)
{
	memcpy(p, rfc1042_header, 6);
	p[6] = 0x08;
	p[7] = 0x00;
	for (int i = 8; i < len; i++)
		p[i] = (u8)(fill + i);
	return len;
}

static int mk_eapol_payload(u8 *p, u8 msg)
{
	memcpy(p, rfc1042_header, 6);
	p[6] = 0x88;
	p[7] = 0x8e;
	p[8] = 0x02; /* version */
	p[9] = 0x03; /* EAPOL-Key */
	p[10] = 0x00;
	p[11] = 0x04;
	p[12] = msg;
	p[13] = 0xee;
	p[14] = 0xee;
	p[15] = 0xee;
	return 16;
}

/* the elements of the last (re)association request the AP got */
static u8 g_assoc_ies[1024];
static int g_assoc_ies_len;

/* the last probe request on the air (any channel): its elements */
static u8 g_preq_ies[1024];
static int g_preq_ies_len, g_preqs;

/* The AP takes one frame the STA sent. */
static void ap_handle(sk_buff_t *skb, bool hw_key)
{
	struct ieee80211_hdr *h = (void *)skb->data;
	u16 fc;
	int hl;

	if (skb->len < 10)
		return;
	if (skb->len >= 24 && ieee80211_is_probe_req(h->frame_control)) {
		g_preqs++;
		g_preq_ies_len = min_t(int, (int)skb->len - 24,
				       (int)sizeof(g_preq_ies));
		memcpy(g_preq_ies, skb->data + 24, (size_t)g_preq_ies_len);
	}
	fc = le16_to_cpu(h->frame_control);
	if (!ieee80211_is_ctl(h->frame_control) && skb->len < 24)
		return;
	if (skb->hash && skb->hash != AP_FREQ)
		return; /* not on the AP's channel */
	if (!g_apsim.on)
		return;
	hl = hdr_len_of(skb->data);
	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT) {
		u16 st = fc & IEEE80211_FCTL_STYPE;

		if (st == IEEE80211_STYPE_PROBE_REQ) {
			g_apsim.probes++;
			ap_beacon(true, h->addr2);
		} else if (st == IEEE80211_STYPE_AUTH &&
			   ether_addr_equal(h->addr1, g_ap)) {
			u8 body[6] = { 0, 0, 2, 0, 0, 0 };

			g_apsim.auths++;
			ap_send_mgmt(IEEE80211_STYPE_AUTH, h->addr2, body, 6);
		} else if ((st == IEEE80211_STYPE_ASSOC_REQ ||
			    st == IEEE80211_STYPE_REASSOC_REQ) &&
			   ether_addr_equal(h->addr1, g_ap)) {
			u8 body[512];
			int n, fixed = st == IEEE80211_STYPE_ASSOC_REQ ? 4 : 10;

			g_apsim.assocs++;
			g_assoc_ies_len = 0;
			if ((int)skb->len > 24 + fixed &&
			    skb->len - 24 - fixed <= sizeof(g_assoc_ies)) {
				g_assoc_ies_len = (int)skb->len - 24 - fixed;
				memcpy(g_assoc_ies, skb->data + 24 + fixed,
				       (size_t)g_assoc_ies_len);
			}
			put_unaligned_le16(WLAN_CAPABILITY_ESS |
						   WLAN_CAPABILITY_PRIVACY,
					   body);
			put_unaligned_le16(0, body + 2);
			put_unaligned_le16(0xc001, body + 4);
			n = 6 + ap_ies(body + 6, true);
			ap_send_mgmt(st == IEEE80211_STYPE_ASSOC_REQ ?
					     IEEE80211_STYPE_ASSOC_RESP :
					     IEEE80211_STYPE_REASSOC_RESP,
				     h->addr2, body, n);
		} else if (st == IEEE80211_STYPE_DEAUTH ||
			   st == IEEE80211_STYPE_DISASSOC) {
			g_apsim.deauth_rx++;
		} else if (st == IEEE80211_STYPE_ACTION && skb->len >= 26 &&
			   skb->data[24] == WLAN_CATEGORY_BACK) {
			const u8 *a = skb->data + 24;

			if (a[1] == WLAN_ACTION_ADDBA_REQ && skb->len >= 24 + 9) {
				u16 capab = get_unaligned_le16(a + 3);
				u8 body[9];

				g_apsim.addba_req++;
				g_apsim.addba_token = a[2];
				g_apsim.addba_tid = (u8)((capab >> 2) & 0xf);
				g_apsim.addba_buf = (u16)(capab >> 6);
				g_apsim.addba_timeout = get_unaligned_le16(a + 5);
				g_apsim.addba_ssn = get_unaligned_le16(a + 7) >> 4;
				if (!g_apsim.addba_answer)
					return;
				body[0] = WLAN_CATEGORY_BACK;
				body[1] = WLAN_ACTION_ADDBA_RESP;
				body[2] = a[2];
				put_unaligned_le16(g_apsim.addba_status, body + 3);
				capab = (u16)(2 | g_apsim.addba_tid << 2 |
					      g_apsim.addba_resp_buf << 6);
				if (g_apsim.addba_resp_amsdu)
					capab |= 1;
				put_unaligned_le16(capab, body + 5);
				put_unaligned_le16(g_apsim.addba_resp_timeout,
						   body + 7);
				ap_send_mgmt(IEEE80211_STYPE_ACTION, h->addr2,
					     body, 9);
			} else if (a[1] == WLAN_ACTION_DELBA &&
				   skb->len >= 24 + 6) {
				g_apsim.delba_rx++;
				g_apsim.delba_params = get_unaligned_le16(a + 2);
				g_apsim.delba_reason = get_unaligned_le16(a + 4);
			}
		}
		return;
	}
	if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_CTL) {
		if (ieee80211_is_back_req(h->frame_control) && skb->len >= 20) {
			g_apsim.bar_rx++;
			g_apsim.bar_ssn = get_unaligned_le16(skb->data + 18) >> 4;
		}
		return;
	}
	if ((fc & IEEE80211_FCTL_FTYPE) != IEEE80211_FTYPE_DATA)
		return;
	if (ieee80211_is_any_nullfunc(h->frame_control)) {
		g_apsim.nullfunc_rx++;
		return;
	}
	{
		u8 *data = skb->data + hl;
		int len = (int)skb->len - hl;

		if (ieee80211_has_protected(h->frame_control)) {
			u8 aad[CRYPTO80211_AAD_MAX], nonce[16];
			size_t aad_len;
			u64 pn;
			int mic = g_apsim.cipher == WLAN_CIPHER_SUITE_GCMP_256 ?
					  16 : 8;

			if (hw_key) {
				/* the "hardware" sent it encrypted: the frame
				 * left the stack in plain text with IV room
				 * missing; the payload is the plaintext */
			} else {
				T_ASSERT(len >= 8 + mic);
				pn = (u64)data[0] | (u64)data[1] << 8 |
				     (u64)data[4] << 16 | (u64)data[5] << 24 |
				     (u64)data[6] << 32 | (u64)data[7] << 40;
				T_ASSERT(pn > g_apsim.rx_pn_last);
				g_apsim.rx_pn_last = pn;
				aad_len = crypto80211_ccmp_aad(skb->data,
							       (size_t)hl, 0,
							       aad);
				if (g_apsim.cipher == WLAN_CIPHER_SUITE_GCMP_256) {
					T_EQ(crypto80211_gcmp_nonce(skb->data,
								    (size_t)hl,
								    pn, nonce),
					     0);
					T_EQ(crypto_gcm_decrypt(&g_apsim.gcm,
								nonce, 12, aad,
								aad_len,
								data + 8,
								(size_t)(len - 8 - mic),
								data + len - mic),
					     0);
				} else {
					T_EQ(crypto80211_ccmp_nonce(skb->data,
								    (size_t)hl,
								    pn, nonce),
					     0);
					T_EQ(crypto_ccm_decrypt(&g_apsim.ccm,
								nonce, 13, aad,
								aad_len,
								data + 8,
								(size_t)(len - 8 - mic),
								data + len - mic),
					     0);
				}
				data += 8;
				len -= 8 + mic;
			}
		}
		if (len >= 8 && data[6] == 0x88 && data[7] == 0x8e)
			g_apsim.eapol_rx++;
		else
			g_apsim.data_rx++;
		if (len > 0 && len <= (int)sizeof(g_apsim.last_payload)) {
			memcpy(g_apsim.last_payload, data, (size_t)len);
			g_apsim.last_payload_len = len;
		}
	}
}

/* Deliver what the STA sent; acknowledge as the AP would. */
static void air_pump(void)
{
	sk_buff_t *skb;

	while ((skb = skb_dequeue(&g_air))) {
		struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);
		struct ieee80211_hdr *h = (void *)skb->data;
		bool hw_key = info->control.hw_key != NULL;
		bool to_ap = skb->len >= 10 &&
			     (ether_addr_equal(h->addr1, g_ap) ||
			      is_broadcast_ether_addr(h->addr1));
		bool acked;

		ap_handle(skb, hw_key);
		acked = g_apsim.on && g_apsim.ack && to_ap &&
			!(info->flags & IEEE80211_TX_CTL_NO_ACK) &&
			(!skb->hash || skb->hash == AP_FREQ);
		{
			bool ampdu = info->flags & IEEE80211_TX_CTL_AMPDU;

			ieee80211_tx_info_clear_status(info);
			info->status.rates[0].idx = 0;
			info->status.rates[0].count = 1;
			if (ampdu && g_fsm.fail_ampdu_next) {
				/* no BlockAck for it (as iwlwifi reports a
				 * single failed frame of an A-MPDU queue) */
				g_fsm.fail_ampdu_next = false;
				acked = false;
				info->flags |= IEEE80211_TX_STAT_AMPDU_NO_BACK;
			}
		}
		if (acked)
			info->flags |= IEEE80211_TX_STAT_ACK;
		ieee80211_tx_status_skb(g_fsm.hw, skb);
	}
}

/* Let time pass: the fake timer tick, the AP's beacons, the air. */
static void run_ms(int ms)
{
	for (int t = 0; t < ms; t += 5) {
		msleep(5);
		wl_host_tick(1);
		air_pump();
		if (g_apsim.on && g_apsim.beacons &&
		    time_after(jiffies, g_apsim.last_beacon + 100) &&
		    (!g_fsm.cur_freq || g_fsm.cur_freq == AP_FREQ)) {
			g_apsim.last_beacon = jiffies;
			ap_beacon(false, NULL);
		}
	}
}

/* Wait (up to ms, time passing) for an nl80211 event of `cmd'. */
static int wait_ev(u32 port, u8 cmd, int ms, u8 *out, size_t outlen)
{
	static u8 ev[65536];

	for (int i = 0; i < g_evq_n; i++) {
		const struct nlmsghdr *nlh = (const void *)g_evq[i];

		if (port == g_port && nlh->nlmsg_type == g_nl80211_id &&
		    gcmd(nlh) == cmd) {
			if (out)
				memcpy(out, nlh, min_t(size_t, nlh->nlmsg_len, outlen));
			memmove(g_evq[i], g_evq[i + 1],
				(size_t)(g_evq_n - i - 1) * sizeof(g_evq[0]));
			g_evq_n--;
			return 0;
		}
	}
	for (int t = 0; t < ms; t += 5) {
		int n;

		while ((n = hn_recv(port, ev, sizeof(ev))) > 0) {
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
		}
		run_ms(5);
	}
	return -ETIME;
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

/* ===========================================================================
 * Group n80211-core
 * ======================================================================== */

static void t_register(void)
{
	fsm_create();
	T_EQ(g_fsm.starts, 0);
	dev_up();
	T_EQ(g_fsm.starts, 1);
	T_EQ(g_fsm.add_ifs, 1);
	T_ASSERT(ieee80211_sdata_running(g_sdata));
	T_ASSERT(!netif_carrier_ok(g_dev));
	T_ASSERT(g_dev->dormant);
	T_ASSERT(g_fsm.vif == &g_sdata->vif);
	T_ASSERT(g_local->rate_ctrl); /* minstrel for host rate control */
	T_ASSERT(g_dev->ieee80211_ptr == &g_sdata->wdev);
	T_ASSERT(ether_addr_equal(g_dev->dev_addr, g_sta_perm));
	/* what registration sets up for the driver: the signal unit of
	 * SIGNAL_DBM, the SM power save field "disabled" in our HT
	 * capabilities (drivers leave 0 = static), the control port
	 * protocol, the scan element room minus our own elements */
	T_EQ(g_fsm.hw->wiphy->signal_type, CFG80211_SIGNAL_TYPE_MBM);
	T_EQ((fsm_b2.ht_cap.cap & IEEE80211_HT_CAP_SM_PS) >>
		     IEEE80211_HT_CAP_SM_PS_SHIFT,
	     WLAN_HT_CAP_SM_PS_DISABLED);
	T_ASSERT(g_fsm.hw->wiphy->flags & WIPHY_FLAG_CONTROL_PORT_PROTOCOL);
	T_ASSERT(g_fsm.hw->wiphy->max_scan_ie_len > 0 &&
		 g_fsm.hw->wiphy->max_scan_ie_len < IEEE80211_MAX_DATA_LEN);
	/* the driver-facing lookups */
	T_ASSERT(wiphy_to_ieee80211_hw(g_fsm.hw->wiphy) == g_fsm.hw);
	T_ASSERT(ieee80211_vif_to_wdev(&g_sdata->vif) == &g_sdata->wdev);
	g_port = hn_open(1);
	g_events = hn_open(1);
	resolve_family(g_port);
	hn_join(g_events, g_grp_scan);
	hn_join(g_events, g_grp_mlme);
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
	/* what this scan found (a receive fuzzer before may have left
	 * entries of the AP's address with random elements behind: a
	 * hidden-SSID beacon entry outlives the flush of its probe
	 * response entries until the next expiry) */
	if (bss[NL80211_BSS_SEEN_MS_AGO] &&
	    nla_get_u32(bss[NL80211_BSS_SEEN_MS_AGO]) > 1000)
		return;
	if (bss[NL80211_BSS_BSSID] &&
	    ether_addr_equal(nla_data(bss[NL80211_BSS_BSSID]), g_ap))
		g_scan_found++;
}

static void t_scan(void)
{
	struct nlb b;
	struct nlattr *n;
	u32 freqs[2] = { 2412, AP_FREQ };

	g_apsim.on = true;
	g_apsim.ack = true;
	g_apsim.beacons = false; /* only probe responses find it */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "", 0);
	nlb_nest_end(&b, n);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
	nlb_u32(&b, 1, freqs[0]);
	nlb_u32(&b, 2, freqs[1]);
	nlb_nest_end(&b, n);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 3000, NULL, 0), 0);
	T_ASSERT(g_apsim.probes >= 1);
	T_ASSERT(!g_local->scanning);
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	g_scan_found = 0;
	T_EQ(nl_req(g_port, &b, scan_cb, NULL), 0);
	T_EQ(g_scan_found, 1);
	/* back on no channel after the scan (idle) */
	T_ASSERT(!g_local->scan_chandef.chan);
}

static bool c_connected(void)
{
	return g_sdata->vif.cfg.assoc;
}

/* A hardware scan of a driver without SINGLE_SCAN_ON_ALL_BANDS (iwlwifi
 * dvm, ath10k): one request per band, each with that band's channels
 * and probe request elements only; the next one after the driver
 * reported the previous one complete. */
static struct {
	int calls;
	u32 n_channels[4];
	u32 bands[4];
	size_t ie_len[4];
} g_hws;

static int fsm_hw_scan(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		       struct ieee80211_scan_request *hreq)
{
	int c = g_hws.calls;

	(void)hw;
	(void)vif;
	if (c < 4) {
		g_hws.n_channels[c] = hreq->req.n_channels;
		g_hws.bands[c] = 0;
		for (u32 i = 0; i < hreq->req.n_channels; i++)
			g_hws.bands[c] |= BIT(hreq->req.channels[i]->band);
		g_hws.ie_len[c] = hreq->req.ie_len;
	}
	g_hws.calls++;
	return 0;
}

static bool c_hws_two(void)
{
	return g_hws.calls >= 2;
}

static void t_hw_scan_per_band(void)
{
	static struct ieee80211_ops ops;
	const struct ieee80211_ops *saved = g_local->ops;
	struct cfg80211_scan_info info = { .aborted = false };
	struct nlb b;
	struct nlattr *n;

	ops = *saved;
	ops.hw_scan = fsm_hw_scan;
	memset(&g_hws, 0, sizeof(g_hws));
	g_local->ops = &ops;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "", 0);
	nlb_nest_end(&b, n);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
	nlb_u32(&b, 1, 2412);
	nlb_u32(&b, 2, 5180);
	nlb_u32(&b, 3, 2437);
	nlb_nest_end(&b, n);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(g_hws.calls, 1);
	T_EQ(g_hws.n_channels[0], 2);
	T_EQ(g_hws.bands[0], BIT(NL80211_BAND_2GHZ));
	ieee80211_scan_completed(g_fsm.hw, &info);
	T_ASSERT(wait_cond(c_hws_two, 2000));
	T_EQ(g_hws.n_channels[1], 1);
	T_EQ(g_hws.bands[1], BIT(NL80211_BAND_5GHZ));
	T_ASSERT(g_hws.ie_len[0] > 0 && g_hws.ie_len[1] > 0);
	ieee80211_scan_completed(g_fsm.hw, &info);
	T_EQ(wait_ev(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 3000, NULL, 0), 0);
	T_EQ(g_hws.calls, 2);
	T_ASSERT(!g_local->scanning);
	g_local->ops = saved;
}

/* AUTHENTICATE + ASSOCIATE as wpa_supplicant does them. */
static void do_connect(void)
{
	static const u8 rsn[] = { 0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
				  0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
				  0x00, 0x0f, 0xac, 0x02, 0x00, 0x00 };
	u32 ciph = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_PSK;
	u8 ev[2048];
	struct nlb b;

	g_apsim.on = true;
	g_apsim.ack = true;
	g_apsim.beacons = true;
	g_apsim.last_beacon = jiffies;
	ap_beacon(false, NULL); /* the BSS entry for the request */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_AUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, AP_FREQ);
	nlb_put(&b, NL80211_ATTR_SSID, g_ssid, (int)strlen(g_ssid));
	nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_AUTHENTICATE, 2000, ev, sizeof(ev)), 0);
	T_ASSERT(gattr((void *)ev, NL80211_ATTR_FRAME));
	T_ASSERT(g_apsim.auths >= 1);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_ASSOCIATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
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
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_ASSOCIATE, 2000, NULL, 0), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_CONNECT, 2000, ev, sizeof(ev)), 0);
	T_EQ(nla_get_u16(gattr((void *)ev, NL80211_ATTR_STATUS_CODE)), 0);
	T_ASSERT(wait_cond(c_connected, 1000));
	/* carrier on, dormant until the port is authorized */
	T_ASSERT(netif_carrier_ok(g_dev));
	T_ASSERT(g_dev->dormant);
	T_ASSERT(g_fsm.sta_states[IEEE80211_STA_ASSOC] >= 1);
}

static void new_key(const u8 *mac, u8 idx, u32 cipher, const u8 *key,
		    int klen, bool deflt)
{
	struct nlb b;
	struct nlattr *k;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	if (mac)
		nlb_put(&b, NL80211_ATTR_MAC, mac, ETH_ALEN);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, key, klen);
	nlb_u32(&b, NL80211_KEY_CIPHER, cipher);
	nlb_u8(&b, NL80211_KEY_IDX, idx);
	nlb_put(&b, NL80211_KEY_SEQ, "\0\0\0\0\0\0", 6);
	if (deflt)
		nlb_flag(&b, NL80211_KEY_DEFAULT);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void authorize(bool on)
{
	struct nl80211_sta_flag_update fl = {
		.mask = BIT(NL80211_STA_FLAG_AUTHORIZED),
		.set = on ? BIT(NL80211_STA_FLAG_AUTHORIZED) : 0,
	};
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
	nlb_put(&b, NL80211_ATTR_STA_FLAGS2, &fl, sizeof(fl));
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void ctrl_port_tx(u8 msg)
{
	struct nlb b;
	u8 eapol[8] = { 0x02, 0x03, 0x00, 0x04, msg, 0xdd, 0xdd, 0xdd };

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONTROL_PORT_FRAME);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_CONTROL_PORT_ETHERTYPE, ETH_P_PAE);
	nlb_put(&b, NL80211_ATTR_FRAME, eapol, sizeof(eapol));
	nlb_flag(&b, NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void sta_send_ip(int len, u8 fill)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 14 + 128);
	u8 *p;

	T_ASSERT(skb);
	skb_reserve(skb, 128);
	p = skb_put(skb, (unsigned int)len + 14);
	memcpy(p, g_host, ETH_ALEN);
	memcpy(p + 6, g_dev->dev_addr, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	for (int i = 0; i < len; i++)
		p[14 + i] = (u8)(fill + i);
	skb->dev = g_dev;
	skb->protocol = ETH_P_IP; /* host order, as the network core */
	g_dev->xmit(skb, g_dev);
}

static void ap_set_ptk(u32 cipher, const u8 *key, int klen)
{
	g_apsim.cipher = cipher;
	memcpy(g_apsim.ptk, key, (size_t)klen);
	g_apsim.ptk_len = klen;
	g_apsim.tx_pn = 0;
	g_apsim.rx_pn_last = 0;
	if (cipher == WLAN_CIPHER_SUITE_GCMP_256)
		T_EQ(crypto_gcm_setkey(&g_apsim.gcm, key, (size_t)klen), 0);
	else
		T_EQ(crypto_ccm_setkey(&g_apsim.ccm, key, (size_t)klen, 8), 0);
}

static void ap_set_gtk(int idx, const u8 *key)
{
	g_apsim.gtk_idx = idx;
	g_apsim.gtk_pn = 0;
	memcpy(g_apsim.gtk, key, 16);
	T_EQ(crypto_ccm_setkey(&g_apsim.gccm, key, 16, 8), 0);
}

static u64 g_netif_nonlinear; /* frames that reached the core in pieces */

/* the next frame the stack delivered, made linear for the checks */
static sk_buff_t *netif_pop(void)
{
	sk_buff_t *skb = skb_dequeue(&g_netif_rx);

	if (skb && skb_is_nonlinear(skb)) {
		g_netif_nonlinear++;
		T_EQ(skb_linearize(skb), 0);
	}
	return skb;
}

static void netif_flush(void)
{
	skb_queue_purge(&g_netif_rx);
}

/* the 4-way handshake frames through the control port, keys, port */
static void do_handshake(u32 cipher, const u8 *ptk, int ptk_len)
{
	u8 f[256], pl[64];
	u8 ev[2048];
	static const u8 gtk[16] = { 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
				    0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20 };
	int n;

	/* msg 1 from the AP (unencrypted EAPOL) -> the supplicant */
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_eapol_payload(pl, 1),
			  false, 1, 7, false, false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_EQ(wait_ev(g_port, NL80211_CMD_CONTROL_PORT_FRAME, 1000, ev,
		     sizeof(ev)), 0);
	T_EQ(nla_get_u16(gattr((void *)ev, NL80211_ATTR_CONTROL_PORT_ETHERTYPE)),
	     ETH_P_PAE);
	T_EQ(nla_len(gattr((void *)ev, NL80211_ATTR_FRAME)), 8);
	T_EQ(((u8 *)nla_data(gattr((void *)ev, NL80211_ATTR_FRAME)))[4], 1);
	/* msg 2 from the supplicant to the AP */
	ctrl_port_tx(2);
	run_ms(20);
	T_ASSERT(g_apsim.eapol_rx >= 1);
	/* msg 3 and 4 */
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_eapol_payload(pl, 3),
			  false, 2, 7, false, false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_EQ(wait_ev(g_port, NL80211_CMD_CONTROL_PORT_FRAME, 1000, NULL, 0), 0);
	ctrl_port_tx(4);
	run_ms(20);
	T_ASSERT(g_apsim.eapol_rx >= 2);
	/* keys, then the port */
	new_key(g_ap, 0, cipher, ptk, ptk_len, false);
	new_key(NULL, 1, WLAN_CIPHER_SUITE_CCMP, gtk, 16, false);
	ap_set_ptk(cipher, ptk, ptk_len);
	ap_set_gtk(1, gtk);
	T_ASSERT(g_dev->dormant);
	authorize(true);
	T_ASSERT(!g_dev->dormant);
	T_ASSERT(netif_carrier_ok(g_dev));
	T_ASSERT(g_fsm.sta_states[IEEE80211_STA_AUTHORIZED] >= 1);
}

static void check_rx_ip(int len, u8 fill)
{
	sk_buff_t *skb;

	T_ASSERT((skb = netif_pop()));
	T_EQ(skb->len, (u32)len + 14);
	T_ASSERT(ether_addr_equal(skb->data, g_dev->dev_addr));
	T_ASSERT(ether_addr_equal(skb->data + 6, g_host));
	T_EQ(skb->data[12], 0x08);
	T_EQ(skb->data[13], 0x00);
	T_EQ(skb->protocol, ETH_P_IP); /* host order towards the core */
	for (int i = 8; i < len + 6; i++)
		if (skb->data[14 + i - 8] != (u8)(fill + i)) {
			T_ASSERT(0);
			break;
		}
	skb_free(skb);
}

static void data_both_ways(bool encrypt, int rounds)
{
	u8 f[2100], pl[1600];
	int n, plen = 1000;

	for (int r = 0; r < rounds; r++) {
		u8 fill = (u8)(r * 7);
		u16 seq = (u16)(100 + r);

		netif_flush();
		n = ap_build_data(f, g_dev->dev_addr, pl,
				  mk_ip_payload(pl, plen + 8, fill), encrypt,
				  seq, 0, false, false, 0, false, NULL, false);
		sta_rx_raw(f, n, AP_FREQ, 0);
		check_rx_ip(plen, fill);
		/* and the other way */
		g_apsim.data_rx = 0;
		sta_send_ip(plen, fill);
		run_ms(5);
		T_EQ(g_apsim.data_rx, 1);
		T_EQ(g_apsim.last_payload_len, plen + 8);
		T_EQ(g_apsim.last_payload[6], 0x08);
		for (int i = 0; i < plen; i++)
			if (g_apsim.last_payload[8 + i] != (u8)(fill + i)) {
				T_ASSERT(0);
				break;
			}
	}
}

static void t_connect_ccmp(void)
{
	static const u8 tk[16] = { 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
				   0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf };

	g_fsm.hw_crypto = false;
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	data_both_ways(true, 5);
	T_ASSERT(atomic64_read(&n80211_stats.tx_fast) >= 5);
}

static void t_replay_dup(void)
{
	u8 f[2100], f2[2100], pl[512];
	int n, plen = 300;
	u64 rp0 = (u64)atomic64_read(&n80211_stats.rx_replay);
	u64 dup0 = (u64)atomic64_read(&n80211_stats.rx_dup);

	netif_flush();
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, plen + 8, 3),
			  true, 500, 0, false, false, 0, false, NULL, false);
	memcpy(f2, f, (size_t)n);
	sta_rx_raw(f, n, AP_FREQ, 0);
	check_rx_ip(plen, 3);
	/* the same frame again, retransmitted: a duplicate */
	((struct ieee80211_hdr *)f2)->frame_control |=
		cpu_to_le16(IEEE80211_FCTL_RETRY);
	sta_rx_raw(f2, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	T_EQ((u64)atomic64_read(&n80211_stats.rx_dup), dup0 + 1);
	/* the same PN with a new sequence number: a replay */
	memcpy(f2, f, (size_t)n);
	((struct ieee80211_hdr *)f2)->seq_ctrl = cpu_to_le16(501 << 4);
	sta_rx_raw(f2, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	T_EQ((u64)atomic64_read(&n80211_stats.rx_replay), rp0 + 1);
	/* a tampered frame fails the MIC */
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, plen + 8, 4),
			  true, 502, 0, false, false, 0, false, NULL, false);
	f[40] ^= 0x01;
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	/* an unencrypted data frame after the keys: dropped */
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, plen + 8, 5),
			  false, 503, 0, false, false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	/* and the next good one still passes */
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, plen + 8, 6),
			  true, 504, 0, false, false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	check_rx_ip(plen, 6);
}

static void t_defrag(void)
{
	u8 f[1200], pl[1200], whole[1200];
	int n, plen = 900, half;
	u64 d0 = (u64)atomic64_read(&n80211_stats.rx_defrag);

	netif_flush();
	mk_ip_payload(whole, plen + 8, 9);
	half = (plen + 8) / 2;
	memcpy(pl, whole, (size_t)half);
	n = ap_build_data(f, g_dev->dev_addr, pl, half, true, 600, 0, false,
			  true, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	memcpy(pl, whole + half, (size_t)(plen + 8 - half));
	n = ap_build_data(f, g_dev->dev_addr, pl, plen + 8 - half, true, 600,
			  0, false, false, 1, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	check_rx_ip(plen, 9);
	T_EQ((u64)atomic64_read(&n80211_stats.rx_defrag), d0 + 1);
	/* a fragment with a PN gap is refused (mixed-key/fragment attacks) */
	memcpy(pl, whole, (size_t)half);
	n = ap_build_data(f, g_dev->dev_addr, pl, half, true, 601, 0, false,
			  true, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	g_apsim.tx_pn += 5;
	memcpy(pl, whole + half, (size_t)(plen + 8 - half));
	n = ap_build_data(f, g_dev->dev_addr, pl, plen + 8 - half, true, 601,
			  0, false, false, 1, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
}

static void t_amsdu(void)
{
	u8 f[2100], pl[2000];
	int n, off = 0, i;
	u64 a0 = (u64)atomic64_read(&n80211_stats.rx_amsdu);

	netif_flush();
	for (i = 0; i < 3; i++) {
		u8 *sub = pl + off;
		int body = 200 + i * 10;

		memcpy(sub, g_dev->dev_addr, ETH_ALEN);
		memcpy(sub + 6, g_host, ETH_ALEN);
		put_unaligned_be16((u16)(body + 8), sub + 12);
		mk_ip_payload(sub + 14, body + 8, (u8)(20 + i));
		off += 14 + body + 8;
		if (i < 2)
			while (off & 3)
				pl[off++] = 0;
	}
	n = ap_build_data(f, g_dev->dev_addr, pl, off, true, 700, 0, true,
			  false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	for (i = 0; i < 3; i++)
		check_rx_ip(200 + i * 10, (u8)(20 + i));
	T_EQ((u64)atomic64_read(&n80211_stats.rx_amsdu), a0 + 1);
}

/* A sender piling up fragments past the largest MSDU: refused at the
 * first fragment too many, nothing delivered, the cache still works.  The
 * sizes add up to 65536 + 100 bytes: a 16-bit count of the collected bytes
 * would wrap to 100 and the reassembly copy would overrun the buffer. */
static void t_defrag_overflow(void)
{
	static u8 f[4600], pl[4500];
	struct ieee80211_local *local = hw_to_local(g_fsm.hw);
	unsigned long drops0 = local->rx_handlers_drop_defrag;
	int n;

	netif_flush();
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, 100, 1),
			  true, 650, 0, false, true, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	for (int i = 1; i <= 15; i++) {
		int plen = i < 15 ? 4376 : 4372;

		memset(pl, (u8)i, (size_t)plen);
		n = ap_build_data(f, g_dev->dev_addr, pl, plen, true, 650, 0,
				  false, i < 15, (u8)i, false, NULL, false);
		sta_rx_raw(f, n, AP_FREQ, 0);
	}
	T_ASSERT(!netif_pop());
	T_ASSERT(local->rx_handlers_drop_defrag > drops0);
	/* three fragments whose tail is 2400 bytes: over the limit too */
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, 200, 2),
			  true, 651, 0, false, true, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	for (int i = 1; i <= 3; i++) {
		memset(pl, 0x33, 800);
		n = ap_build_data(f, g_dev->dev_addr, pl, 800, true, 651, 0,
				  false, i < 3, (u8)i, false, NULL, false);
		sta_rx_raw(f, n, AP_FREQ, 0);
	}
	T_ASSERT(!netif_pop());
	/* a legitimate fragmented frame still goes through */
	t_defrag();
}

/* A plain MSDU with the A-MSDU bit set (the bit is outside the integrity
 * check of a non-SPP link): its first "subframe" names the LLC/SNAP header
 * as the destination and the frame is refused (A-MSDU injection).  And a
 * subframe for another station of an A-MSDU sent to us is dropped. */
static void t_amsdu_inject(void)
{
	u8 f[2100], pl[2000];
	int n, off = 0;
	u64 a0 = (u64)atomic64_read(&n80211_stats.rx_amsdu);
	static const u8 other[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

	netif_flush();
	/* rfc1042 read as the destination, 0x0800 and 4 bytes as the
	 * source, then the "length" 40 of a subframe that fits exactly */
	mk_ip_payload(pl, 14 + 40, 7);
	put_unaligned_be16(40, pl + 12);
	n = ap_build_data(f, g_dev->dev_addr, pl, 14 + 40, true, 710, 0, true,
			  false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	/* two subframes, the second for another station */
	for (int i = 0; i < 2; i++) {
		u8 *sub = pl + off;
		int body = 120;

		memcpy(sub, i ? other : g_dev->dev_addr, ETH_ALEN);
		memcpy(sub + 6, g_host, ETH_ALEN);
		put_unaligned_be16((u16)(body + 8), sub + 12);
		mk_ip_payload(sub + 14, body + 8, (u8)(40 + i));
		off += 14 + body + 8;
		if (!i)
			while (off & 3)
				pl[off++] = 0;
	}
	n = ap_build_data(f, g_dev->dev_addr, pl, off, true, 711, 0, true,
			  false, 0, false, NULL, false);
	sta_rx_raw(f, n, AP_FREQ, 0);
	check_rx_ip(120, 40);
	T_ASSERT(!netif_pop());
	T_ASSERT((u64)atomic64_read(&n80211_stats.rx_amsdu) >= a0 + 1);
}

/* ieee80211_rx_list(): the frames ready for the core collect on the
 * caller's list (a driver hands them over after its receive lock). */
static void t_rx_list(void)
{
	u8 f[2100], pl[1600];
	int n, plen = 500;
	LIST_HEAD(list);

	netif_flush();
	for (int i = 0; i < 3; i++) {
		sk_buff_t *skb;
		struct ieee80211_rx_status *st;

		n = ap_build_data(f, g_dev->dev_addr, pl,
				  mk_ip_payload(pl, plen + 8, (u8)(50 + i)),
				  true, (u16)(720 + i), 0, false, false, 0,
				  false, NULL, false);
		skb = rx_skb_of(f, n);
		st = IEEE80211_SKB_RXCB(skb);
		memset(st, 0, sizeof(*st));
		st->freq = AP_FREQ;
		st->band = AP_FREQ > 5000 ? NL80211_BAND_5GHZ :
					    NL80211_BAND_2GHZ;
		st->signal = -40;
		st->encoding = RX_ENC_LEGACY;
		st->rate_idx = AP_FREQ > 5000 ? 0 : 4;
		rcu_read_lock();
		ieee80211_rx_list(g_fsm.hw, NULL, skb, &list);
		rcu_read_unlock();
	}
	T_ASSERT(!netif_pop()); /* nothing handed over yet */
	T_ASSERT(!list_empty(&list));
	netif_receive_skb_list(&list);
	T_ASSERT(list_empty(&list));
	for (int i = 0; i < 3; i++)
		check_rx_ip(plen, (u8)(50 + i));
	T_ASSERT(!netif_pop());
}

static void t_group_rekey(void)
{
	static const u8 gtk2[16] = { 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
				     0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e,
				     0x3f, 0x40 };
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	u8 f[600], pl[400];
	int n;
	sk_buff_t *skb;

	/* multicast with the first GTK */
	netif_flush();
	n = ap_build_data(f, bcast, pl, mk_ip_payload(pl, 108, 1), true, 800,
			  0, false, false, 0, false, NULL, true);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT((skb = netif_pop()));
	T_EQ(skb->pkt_type, PACKET_BROADCAST);
	skb_free(skb);
	/* rekey to index 2 (the 2nd key of the group handshake) */
	new_key(NULL, 2, WLAN_CIPHER_SUITE_CCMP, gtk2, 16, false);
	ap_set_gtk(2, gtk2);
	n = ap_build_data(f, bcast, pl, mk_ip_payload(pl, 108, 2), true, 801,
			  0, false, false, 0, false, NULL, true);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT((skb = netif_pop()));
	skb_free(skb);
	/* a frame with a key index nobody installed is dropped */
	g_apsim.gtk_idx = 3;
	n = ap_build_data(f, bcast, pl, mk_ip_payload(pl, 108, 2), true, 802,
			  0, false, false, 0, false, NULL, true);
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	g_apsim.gtk_idx = 2;
	/* the sequence counter of a key (GET_KEY: no key material) */
	{
		struct nlb b;

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_KEY);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
		nlb_u8(&b, NL80211_ATTR_KEY_IDX, 2);
		T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	}
}

/* ===========================================================================
 * Software scans: passive channels, probe request elements, scanning
 * while associated, on-channel scans
 * ======================================================================== */

/* A scan of `freqs' (none: all channels) with the wildcard SSID, user
 * elements, a 2.4 GHz rate set (n_rates 0: none given) and scan flags. */
static int sw_scan(const u32 *freqs, int nf, const u8 *ie, int ie_len,
		   const u8 *rates24, int n_rates, u32 flags, int wait_ms)
{
	struct nlb b;
	struct nlattr *n;
	int ret;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "", 0);
	nlb_nest_end(&b, n);
	if (nf) {
		n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
		for (int i = 0; i < nf; i++)
			nlb_u32(&b, (u16)(i + 1), freqs[i]);
		nlb_nest_end(&b, n);
	}
	if (ie_len)
		nlb_put(&b, NL80211_ATTR_IE, ie, ie_len);
	if (n_rates) {
		n = nlb_nest(&b, NL80211_ATTR_SCAN_SUPP_RATES);
		nlb_put(&b, NL80211_BAND_2GHZ, rates24, n_rates);
		nlb_nest_end(&b, n);
	}
	if (flags)
		nlb_u32(&b, NL80211_ATTR_SCAN_FLAGS, flags);
	ret = nl_req(g_port, &b, NULL, NULL);
	if (ret)
		return ret;
	ret = wait_ev(g_events, NL80211_CMD_NEW_SCAN_RESULTS, wait_ms, NULL, 0);
	/* the results are reported before the scan's completion has put the
	 * radio back on its operating channel; that ends under the wiphy
	 * lock */
	wiphy_lock(g_fsm.hw->wiphy);
	wiphy_unlock(g_fsm.hw->wiphy);
	return ret;
}

/* A passive (no-IR) channel: no probe until a beacon of a BSS is heard
 * there, then the probes of an active scan. */
static void t_scan_passive(void)
{
	struct ieee80211_channel *ch = &fsm_ch2[AP_CHAN - 1];
	u32 freqs[2] = { 2412, AP_FREQ }, saved = ch->flags;

	T_EQ((int)ch->center_freq, AP_FREQ);
	ch->flags |= IEEE80211_CHAN_NO_IR;
	g_apsim.on = true;
	g_apsim.ack = true;
	/* nothing beacons: the channel stays passive */
	g_apsim.beacons = false;
	g_apsim.probes = 0;
	g_tune.n = 0;
	T_EQ(sw_scan(freqs, 2, NULL, 0, NULL, 0, 0, 3000), 0);
	T_EQ(g_apsim.probes, 0);
	/* not associated: the scan channels one after the other, never
	 * back in between */
	for (int i = 0; i < g_tune.n; i++)
		T_ASSERT(g_tune.freq[i] == 2412 || g_tune.freq[i] == AP_FREQ);
	/* the AP beacons: heard on the channel, then probed */
	g_apsim.beacons = true;
	g_apsim.last_beacon = jiffies - 101;
	T_EQ(sw_scan(freqs, 2, NULL, 0, NULL, 0, 0, 3000), 0);
	T_ASSERT(g_apsim.probes >= 1);
	g_apsim.beacons = false;
	ch->flags = saved;
}

static const u8 *preq_elem(u8 id, int *at)
{
	for (int p = 0; p + 2 <= g_preq_ies_len; p += 2 + g_preq_ies[p + 1]) {
		if (g_preq_ies[p] == id) {
			if (at)
				*at = p;
			return g_preq_ies + p;
		}
	}
	return NULL;
}

/* The probe request's elements: the scan's rate set, the user's
 * elements at their place in the element order (extended capabilities
 * before VHT, after HT; vendor ones last), the minimal content when
 * asked. */
static void t_scan_ies(void)
{
	/* (in element order, as wpa_supplicant builds them: the stack
	 * puts its own elements between them) */
	static const u8 ie[] = {
		WLAN_EID_EXT_CAPABILITY, 8, 0x04, 0, 0, 0, 0, 0, 0, 0x40,
		WLAN_EID_VENDOR_SPECIFIC, 4, 0x00, 0x50, 0xf2, 0x08,
	};
	static const u8 rates[] = { 12, 18, 24 }; /* 6, 9, 12 Mbit/s */
	u32 freqs[1] = { 2412 };
	const u8 *r;
	int at_ht = -1, at_ext = -1, at_vend = -1, at_ds = -1;

	g_apsim.on = true;
	g_preqs = 0;
	T_EQ(sw_scan(freqs, 1, ie, sizeof(ie), rates, sizeof(rates), 0, 3000), 0);
	T_ASSERT(g_preqs >= 1);
	r = preq_elem(WLAN_EID_SUPP_RATES, NULL);
	T_ASSERT(r && r[1] == 3 && r[2] == 12 && r[3] == 18 && r[4] == 24);
	T_ASSERT(!preq_elem(WLAN_EID_EXT_SUPP_RATES, NULL));
	T_ASSERT(preq_elem(WLAN_EID_DS_PARAMS, &at_ds));
	T_ASSERT(preq_elem(WLAN_EID_HT_CAPABILITY, &at_ht));
	T_ASSERT(preq_elem(WLAN_EID_EXT_CAPABILITY, &at_ext));
	T_ASSERT(preq_elem(WLAN_EID_VENDOR_SPECIFIC, &at_vend));
	T_ASSERT(at_ds < at_ht && at_ht < at_ext);
	T_ASSERT(at_vend > at_ext);
	/* minimal content: rates and DS parameters, then the user's
	 * elements; no HT capabilities */
	g_preqs = 0;
	T_EQ(sw_scan(freqs, 1, ie, sizeof(ie), NULL, 0,
		     NL80211_SCAN_FLAG_MIN_PREQ_CONTENT, 3000), 0);
	T_ASSERT(g_preqs >= 1);
	T_ASSERT(!preq_elem(WLAN_EID_HT_CAPABILITY, NULL));
	T_ASSERT(preq_elem(WLAN_EID_EXT_CAPABILITY, NULL));
	r = preq_elem(WLAN_EID_SUPP_RATES, NULL);
	T_ASSERT(r && r[1] == 8);
	T_ASSERT(preq_elem(WLAN_EID_EXT_SUPP_RATES, NULL));
}

/* Associated: the AP's beacon rate on the link; a scan of every channel
 * goes back to the operating channel whenever it would stay away more
 * than 125 ms; a scan of the operating channel alone never leaves it. */
static void t_scan_connected(void)
{
	struct ieee80211_supported_band *sb = g_fsm.hw->wiphy->bands[NL80211_BAND_2GHZ];
	u32 one[1] = { AP_FREQ };
	unsigned long left = 0, longest = 0;
	int back = 0, configs;

	T_ASSERT(g_sdata->vif.cfg.assoc);
	/* the beacons come at 6 Mbit/s (rate index 4) */
	T_ASSERT(g_sdata->vif.bss_conf.beacon_rate == &sb->bitrates[4]);
	g_tune.n = 0;
	T_EQ(sw_scan(NULL, 0, NULL, 0, NULL, 0, 0, 20000), 0);
	T_ASSERT(g_sdata->vif.cfg.assoc);
	for (int i = 0; i < g_tune.n; i++) {
		if (g_tune.freq[i] != AP_FREQ) {
			if (!left)
				left = g_tune.at[i];
			continue;
		}
		if (left) {
			longest = max(longest, g_tune.at[i] - left);
			if (i + 1 < g_tune.n)
				back++;
			left = 0;
		}
	}
	kprintf("  scan while associated: %d channel changes, %d returns, longest away %lu ms\n",
		g_tune.n, back, longest);
	T_ASSERT(back >= 2);
	/* 125 ms, plus the last channel's time (a passive one) */
	T_ASSERT(longest <= HZ / 8 + HZ / 9 + 10);
	/* the operating channel alone: scanned on it */
	g_tune.n = 0;
	configs = g_fsm.configs;
	g_apsim.probes = 0;
	T_EQ(sw_scan(one, 1, NULL, 0, NULL, 0, 0, 3000), 0);
	/* (the channel is configured again while scanning, as the original
	 * forces it for drivers that program it differently then: always
	 * the operating one) */
	for (int i = 0; i < g_tune.n; i++)
		T_EQ(g_tune.freq[i], AP_FREQ);
	T_ASSERT(g_apsim.probes >= 1);
	T_ASSERT(netif_carrier_ok(g_dev));
	(void)configs;
}

static void t_beacon_rate_gone(void)
{
	/* (after deauth_from_ap) */
	T_ASSERT(!g_sdata->vif.cfg.assoc);
	T_ASSERT(!g_sdata->vif.bss_conf.beacon_rate);
}

static void t_station_info(void)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_STATION);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static bool c_disconnected(void)
{
	return !g_sdata->vif.cfg.assoc;
}

static void t_deauth_from_ap(void)
{
	u8 body[2];
	u8 ev[2048];

	put_unaligned_le16(WLAN_REASON_DEAUTH_LEAVING, body);
	ap_send_mgmt(IEEE80211_STYPE_DEAUTH, g_dev->dev_addr, body, 2);
	T_EQ(wait_ev(g_events, NL80211_CMD_DEAUTHENTICATE, 2000, ev, sizeof(ev)), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_DISCONNECT, 2000, NULL, 0), 0);
	T_ASSERT(wait_cond(c_disconnected, 1000));
	T_ASSERT(!netif_carrier_ok(g_dev));
	T_ASSERT(g_dev->dormant);
	rcu_read_lock();
	T_ASSERT(!sta_info_get(g_sdata, g_ap));
	rcu_read_unlock();
}

static void t_gcmp(void)
{
	u8 tk[32];

	for (int i = 0; i < 32; i++)
		tk[i] = (u8)(0x40 + i);
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_GCMP_256, tk, 32);
	data_both_ways(true, 3);
}

static void t_deauth_by_us(void)
{
	struct nlb b;

	g_apsim.deauth_rx = 0;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEAUTHENTICATE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
	nlb_u16(&b, NL80211_ATTR_REASON_CODE, WLAN_REASON_DEAUTH_LEAVING);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_DEAUTHENTICATE, 1000, NULL, 0), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_DISCONNECT, 1000, NULL, 0), 0);
	run_ms(10);
	T_EQ(g_apsim.deauth_rx, 1);
	T_ASSERT(!netif_carrier_ok(g_dev));
}

/* ===========================================================================
 * Idle: CONF_IDLE as the radio's users come and go
 * ======================================================================== */

static int g_new_ifindex;
static void new_iface_cb(const struct nlmsghdr *nlh, void *ctx)
{
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_IFINDEX);

	(void)ctx;
	if (a)
		g_new_ifindex = (int)nla_get_u32(a);
}

static bool c_hw_idle(void)
{
	return g_fsm.hw->conf.flags & IEEE80211_CONF_IDLE;
}

static bool c_hw_awake(void)
{
	return !c_hw_idle();
}

/* The driver sees IEEE80211_CONF_IDLE whenever nothing uses the radio
 * (it starts so: registration), and leaves it before the radio is
 * needed: a software scan, a channel context (a connection, the radio's
 * own monitor), a monitor interface, a remain-on-channel; the
 * interface's vif->cfg.idle follows its channel context. */
static void t_idle(void)
{
	struct ieee80211_local *l = g_local;
	struct nlb b;
	struct nlattr *n;
	int changes;
	net_device_t *mon;

	/* up, not connected, not scanning: idle, and the driver was told
	 * with the first configuration */
	T_ASSERT(!g_sdata->vif.cfg.assoc);
	T_ASSERT(c_hw_idle());
	T_ASSERT(g_fsm.idle_changes >= 1);
	T_ASSERT(g_sdata->vif.cfg.idle);
	T_ASSERT(list_empty(&l->chanctx_list));

	/* a software scan: awake for it, idle again after it, never tuned
	 * while idle */
	g_fsm.tuned_idle = 0;
	changes = g_fsm.idle_changes;
	g_apsim.on = true;
	g_apsim.beacons = false;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
	nlb_u32(&b, 1, 2412);
	nlb_u32(&b, 2, AP_FREQ);
	nlb_nest_end(&b, n);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(c_hw_awake());
	T_EQ(wait_ev(g_events, NL80211_CMD_NEW_SCAN_RESULTS, 3000, NULL, 0), 0);
	T_ASSERT(c_hw_idle());
	T_EQ(g_fsm.idle_changes, changes + 2);
	T_EQ(g_fsm.tuned_idle, 0);

	/* a connection: awake from before the channel context until after
	 * it is gone; the interface not idle meanwhile */
	changes = g_fsm.bss_idle_changes;
	do_connect();
	T_ASSERT(c_hw_awake());
	T_ASSERT(!list_empty(&l->chanctx_list));
	T_ASSERT(!g_sdata->vif.cfg.idle);
	T_ASSERT(g_fsm.bss_idle_changes > changes);
	T_ASSERT(!g_fsm.cfg_idle);
	t_deauth_by_us();
	T_ASSERT(c_hw_idle());
	T_ASSERT(list_empty(&l->chanctx_list));
	T_ASSERT(g_sdata->vif.cfg.idle);
	T_ASSERT(g_fsm.cfg_idle);
	T_EQ(g_fsm.tuned_idle, 0);

	/* a monitor interface: the radio is awake while it is up (its own
	 * monitor holds the monitor channel: the driver did not ask for a
	 * monitor vif, so it never sees one) */
	changes = g_fsm.add_ifs;
	g_new_ifindex = 0;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_IFNAME, "mon0", 5);
	nlb_u32(&b, NL80211_ATTR_IFTYPE, NL80211_IFTYPE_MONITOR);
	T_EQ(nl_req(g_port, &b, new_iface_cb, NULL), 0);
	T_ASSERT(g_new_ifindex > 0);
	mon = dev_get_by_index(g_new_ifindex);
	T_ASSERT(mon);
	rtnl_lock();
	T_EQ(dev_change_flags(mon, IFF_UP), 0);
	rtnl_unlock();
	/* beside the station interface: awake for the monitor (no own
	 * monitor of the radio while another interface is up) */
	T_ASSERT(c_hw_awake());
	T_EQ(l->monitors, 1);
	T_EQ(l->virt_monitors, 1);
	T_ASSERT(l->hw.conf.flags & IEEE80211_CONF_MONITOR);
	T_ASSERT(!rcu_access_pointer(l->monitor_sdata));
	T_EQ(g_fsm.add_ifs, changes);
	rtnl_lock();
	T_EQ(dev_change_flags(mon, 0), 0);
	rtnl_unlock();
	T_ASSERT(c_hw_idle());
	T_EQ(l->monitors, 0);
	T_ASSERT(!(l->hw.conf.flags & IEEE80211_CONF_MONITOR));
	/* alone: the radio's own monitor holds the monitor channel (a
	 * channel context), the first configuration of the started radio
	 * already awake and on that channel */
	rtnl_lock();
	T_EQ(dev_change_flags(g_dev, 0), 0);
	T_EQ(dev_change_flags(mon, IFF_UP), 0);
	rtnl_unlock();
	T_ASSERT(c_hw_awake());
	T_ASSERT(rcu_access_pointer(l->monitor_sdata));
	T_ASSERT(!list_empty(&l->chanctx_list));
	T_EQ(g_fsm.add_ifs, changes);
	T_EQ(g_fsm.cur_freq, 2412);
	T_EQ(g_fsm.tuned_idle, 0);
	rtnl_lock();
	T_EQ(dev_change_flags(mon, 0), 0);
	rtnl_unlock();
	T_ASSERT(!rcu_access_pointer(l->monitor_sdata));
	T_ASSERT(list_empty(&l->chanctx_list));
	T_EQ(l->open_count, 0);
	dev_up();
	T_ASSERT(c_hw_idle());
	dev_put(mon);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DEL_INTERFACE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_new_ifindex);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);

	/* a remain-on-channel (in software here): awake for its time */
	g_fsm.tuned_idle = 0;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_REMAIN_ON_CHANNEL);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, 2437);
	nlb_u32(&b, NL80211_ATTR_DURATION, 30);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_ASSERT(c_hw_awake());
	T_ASSERT(wait_cond(c_hw_idle, 2000));
	T_EQ(g_fsm.tuned_idle, 0);
}

/* ===========================================================================
 * Extended capabilities
 * ======================================================================== */

static const u8 *ie_find(const u8 *ies, int len, u8 id, int *pos)
{
	for (int i = 0; i + 2 <= len && i + 2 + ies[i + 1] <= len;
	     i += 2 + ies[i + 1]) {
		if (ies[i] == id) {
			if (pos)
				*pos = i;
			return ies + i;
		}
	}
	return NULL;
}

static int ie_count(const u8 *ies, int len, u8 id)
{
	int n = 0;

	for (int i = 0; i + 2 <= len && i + 2 + ies[i + 1] <= len;
	     i += 2 + ies[i + 1])
		if (ies[i] == id)
			n++;
	return n;
}

static int g_wiphy_extcapa_len;
static u8 g_wiphy_extcapa[16], g_wiphy_extcapa_mask[16];
static void wiphy_extcapa_cb(const struct nlmsghdr *nlh, void *ctx)
{
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_EXT_CAPA);
	const struct nlattr *m = gattr(nlh, NL80211_ATTR_EXT_CAPA_MASK);

	(void)ctx;
	if (!a || !m || nla_len(a) > 16 || nla_len(m) > 16)
		return;
	g_wiphy_extcapa_len = nla_len(a);
	memcpy(g_wiphy_extcapa, nla_data(a), (size_t)nla_len(a));
	memcpy(g_wiphy_extcapa_mask, nla_data(m), (size_t)nla_len(m));
}

/* CONNECT through the wireless core's SME with the given elements. */
static void sme_connect(const u8 *ies, int ies_len)
{
	u8 ev[2048];
	struct nlb b;

	g_apsim.on = true;
	g_apsim.ack = true;
	g_apsim.beacons = true;
	g_apsim.last_beacon = jiffies;
	ap_beacon(false, NULL);
	g_assoc_ies_len = 0;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONNECT);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_put(&b, NL80211_ATTR_MAC, g_ap, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, AP_FREQ);
	nlb_put(&b, NL80211_ATTR_SSID, g_ssid, (int)strlen(g_ssid));
	nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	nlb_flag(&b, NL80211_ATTR_PRIVACY); /* the AP's beacon has it */
	if (ies_len)
		nlb_put(&b, NL80211_ATTR_IE, ies, ies_len);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_CONNECT, 3000, ev, sizeof(ev)), 0);
	T_EQ(nla_get_u16(gattr((void *)ev, NL80211_ATTR_STATUS_CODE)), 0);
	T_ASSERT(wait_cond(c_connected, 1000));
	T_ASSERT(g_assoc_ies_len > 0);
}

/* What registration offers (operating mode notification always,
 * extended channel switching for a config() driver, which follows its
 * AP's channel switch), what nl80211 reports to user space, and the
 * element the wireless core's SME puts into the association request
 * when user space has none (in element order: after RSN, before a
 * vendor element), or leaves alone when it has one.  A driver's own
 * capabilities stay. */
static void t_ext_capa(void)
{
	static const u8 rsn_vendor[] = {
		0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00,
		0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
		0x00, 0x00,
		0xdd, 0x05, 0x00, 0x50, 0xf2, 0x08, 0x01 };
	static const u8 user_ext[] = { 0x7f, 0x03, 0x00, 0x00, 0x08 };
	static const u8 own_capa[10] = { 0x04, 0, 0, 0, 0, 0, 0, 0, 0, 0x40 };
	struct wiphy *wiphy = g_fsm.hw->wiphy;
	const u8 *e;
	int rsn_pos = -1, ext_pos = -1, vnd_pos = -1;
	struct ieee80211_hw *hw2;
	struct nlb b;

	T_EQ(wiphy->extended_capabilities_len, 8);
	T_ASSERT(wiphy->extended_capabilities == g_local->ext_capa);
	T_ASSERT(wiphy->extended_capabilities_mask == g_local->ext_capa);
	T_ASSERT(wiphy->extended_capabilities[7] & WLAN_EXT_CAPA8_OPMODE_NOTIF);
	T_ASSERT(ieee80211_hw_check(g_fsm.hw, CHANCTX_STA_CSA));
	T_ASSERT(wiphy->extended_capabilities[0] &
		 WLAN_EXT_CAPA1_EXT_CHANNEL_SWITCHING);
	/* no multiple BSSID support asked for: not offered */
	T_ASSERT(!(wiphy->extended_capabilities[2] &
		   WLAN_EXT_CAPA3_MULTI_BSSID_SUPPORT));
	T_ASSERT(!wiphy->support_mbssid);

	/* user space sees them */
	g_wiphy_extcapa_len = 0;
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_GET_WIPHY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	T_EQ(nl_req(g_port, &b, wiphy_extcapa_cb, NULL), 0);
	T_EQ(g_wiphy_extcapa_len, 8);
	T_EQ(memcmp(g_wiphy_extcapa, g_local->ext_capa, 8), 0);
	T_EQ(memcmp(g_wiphy_extcapa_mask, g_local->ext_capa, 8), 0);

	/* no extended capabilities from user space: the device's, in
	 * element order */
	sme_connect(rsn_vendor, sizeof(rsn_vendor));
	T_EQ(ie_count(g_assoc_ies, g_assoc_ies_len, WLAN_EID_EXT_CAPABILITY), 1);
	e = ie_find(g_assoc_ies, g_assoc_ies_len, WLAN_EID_EXT_CAPABILITY,
		    &ext_pos);
	T_ASSERT(e && e[1] == 8);
	T_EQ(memcmp(e + 2, g_local->ext_capa, 8), 0);
	T_ASSERT(ie_find(g_assoc_ies, g_assoc_ies_len, WLAN_EID_RSN, &rsn_pos));
	T_ASSERT(ie_find(g_assoc_ies, g_assoc_ies_len,
			 WLAN_EID_VENDOR_SPECIFIC, &vnd_pos));
	T_ASSERT(rsn_pos < ext_pos && ext_pos < vnd_pos);
	t_deauth_by_us();

	/* user space's own element: the only one, unchanged */
	sme_connect(user_ext, sizeof(user_ext));
	T_EQ(ie_count(g_assoc_ies, g_assoc_ies_len, WLAN_EID_EXT_CAPABILITY), 1);
	e = ie_find(g_assoc_ies, g_assoc_ies_len, WLAN_EID_EXT_CAPABILITY,
		    NULL);
	T_ASSERT(e && e[1] == 3 && e[4] == 0x08 && e[2] == 0);
	t_deauth_by_us();

	/* a driver that sets its own capabilities before registering
	 * keeps them (and multiple BSSID support is announced) */
	hw2 = ieee80211_alloc_hw(0, &fsm_ops);
	T_ASSERT(hw2);
	hw2->wiphy->bands[NL80211_BAND_2GHZ] = &fsm_b2;
	hw2->wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) |
				      BIT(NL80211_IFTYPE_AP);
	hw2->wiphy->extended_capabilities = own_capa;
	hw2->wiphy->extended_capabilities_mask = own_capa;
	hw2->wiphy->extended_capabilities_len = sizeof(own_capa);
	ieee80211_hw_set(hw2, SUPPORTS_MULTI_BSSID);
	ieee80211_hw_set(hw2, NO_AUTO_VIF);
	SET_IEEE80211_PERM_ADDR(hw2, (u8 *)g_ap);
	T_EQ(ieee80211_register_hw(hw2), 0);
	T_ASSERT(hw2->wiphy->extended_capabilities == own_capa);
	T_EQ(hw2->wiphy->extended_capabilities_len, sizeof(own_capa));
	T_ASSERT(hw2->wiphy->support_mbssid);
	T_ASSERT(!hw2->wiphy->support_only_he_mbssid);
	/* the stack's own record has the bits, unused */
	T_ASSERT(hw_to_local(hw2)->ext_capa[2] &
		 WLAN_EXT_CAPA3_MULTI_BSSID_SUPPORT);
	/* AP VLANs follow AP mode (software, never in the driver) */
	T_ASSERT(hw2->wiphy->interface_modes & BIT(NL80211_IFTYPE_AP_VLAN));
	T_ASSERT(hw2->wiphy->software_iftypes & BIT(NL80211_IFTYPE_AP_VLAN));
	T_ASSERT(!(wiphy->interface_modes & BIT(NL80211_IFTYPE_AP_VLAN)));
	/* the idle state a fresh radio starts in */
	T_ASSERT(hw2->conf.flags & IEEE80211_CONF_IDLE);
	ieee80211_unregister_hw(hw2);
	ieee80211_free_hw(hw2);
}

static void t_tkip_mic_failure(void)
{
	u8 tk[32];
	u8 f[600];
	u8 ev[2048];
	struct ieee80211_qos_hdr *h = (void *)f;
	int hl = (int)sizeof(*h), plen = 108, n;
	u8 *iv, *data, mic[8], rc4key[16];
	u16 p1k[5];

	for (int i = 0; i < 32; i++)
		tk[i] = (u8)(0x60 + i);
	do_connect();
	/* keys straight away (the EAPOL exchange is covered elsewhere) */
	new_key(g_ap, 0, WLAN_CIPHER_SUITE_TKIP, tk, 32, false);
	authorize(true);
	/* a TKIP frame whose Michael MIC was made with the wrong key */
	memset(f, 0, sizeof(f));
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
				       IEEE80211_STYPE_QOS_DATA |
				       IEEE80211_FCTL_FROMDS |
				       IEEE80211_FCTL_PROTECTED);
	memcpy(h->addr1, g_dev->dev_addr, ETH_ALEN);
	memcpy(h->addr2, g_ap, ETH_ALEN);
	memcpy(h->addr3, g_host, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16(900 << 4);
	iv = f + hl;
	iv[0] = 0x00; /* TSC1 */
	iv[1] = (0x00 | 0x20) & 0x7f;
	iv[2] = 0x01; /* TSC0 */
	iv[3] = 0x20; /* Ext IV, key 0 */
	put_unaligned_le32(0, iv + 4);
	data = iv + 8;
	mk_ip_payload(data, plen, 7);
	/* Michael with a wrong key: the receiver's MIC check fails */
	crypto_michael_frame(tk /* wrong: the encryption key */, f, data,
			     (size_t)plen, mic);
	memcpy(data + plen, mic, 8);
	crypto_tkip_phase1(tk, g_ap, 0, p1k);
	crypto_tkip_phase2(tk, p1k, 1, rc4key);
	crypto_wep_encrypt(rc4key, 16, data, (size_t)plen + 8);
	n = hl + 8 + plen + 8 + 4;
	netif_flush();
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	T_EQ(wait_ev(g_events, NL80211_CMD_MICHAEL_MIC_FAILURE, 1000, ev,
		     sizeof(ev)), 0);
	T_ASSERT(gattr((void *)ev, NL80211_ATTR_MAC));
	/* the same with the right key passes */
	memset(f, 0, sizeof(f));
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
				       IEEE80211_STYPE_QOS_DATA |
				       IEEE80211_FCTL_FROMDS |
				       IEEE80211_FCTL_PROTECTED);
	memcpy(h->addr1, g_dev->dev_addr, ETH_ALEN);
	memcpy(h->addr2, g_ap, ETH_ALEN);
	memcpy(h->addr3, g_host, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16(901 << 4);
	iv[0] = 0x00;
	iv[1] = 0x20;
	iv[2] = 0x02;
	iv[3] = 0x20;
	put_unaligned_le32(0, iv + 4);
	mk_ip_payload(data, plen, 7);
	crypto_michael_frame(tk + NL80211_TKIP_DATA_OFFSET_RX_MIC_KEY, f, data,
			     (size_t)plen, mic);
	memcpy(data + plen, mic, 8);
	crypto_tkip_phase2(tk, p1k, 2, rc4key);
	crypto_wep_encrypt(rc4key, 16, data, (size_t)plen + 8);
	sta_rx_raw(f, n, AP_FREQ, 0);
	check_rx_ip(plen - 8, 7);
	t_deauth_by_us();
}

static int g_restart_starts = 2; /* driver starts once restarted */

static bool c_restarted(void)
{
	return g_fsm.starts >= g_restart_starts && !g_local->in_reconfig;
}

static void t_hw_crypto_restart(void)
{
	static const u8 tk[16] = { 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
				   0xb8, 0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf };
	u8 f[2100], pl[1600], plain[2100];
	int n, plen = 800, sk0, st0, if0, starts0;
	u64 fast0;
	struct ieee80211_qos_hdr *h;

	g_fsm.hw_crypto = true;
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	T_ASSERT(g_fsm.set_keys >= 2);
	/* received: the "hardware" decrypted and checked the PN */
	fast0 = (u64)atomic64_read(&n80211_stats.rx_fast);
	netif_flush();
	n = ap_build_data(plain, g_dev->dev_addr, pl,
			  mk_ip_payload(pl, plen + 8, 11), false, 1000, 0,
			  false, false, 0, false, NULL, false);
	h = (void *)plain;
	h->frame_control |= cpu_to_le16(IEEE80211_FCTL_PROTECTED);
	sta_rx_raw(plain, n, AP_FREQ,
		   RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED |
			   RX_FLAG_MIC_STRIPPED | RX_FLAG_PN_VALIDATED);
	check_rx_ip(plen, 11);
	T_EQ((u64)atomic64_read(&n80211_stats.rx_fast), fast0 + 1);
	/* sent: the frame leaves the stack in plain text for the hardware */
	g_apsim.data_rx = 0;
	sta_send_ip(plen, 12);
	run_ms(5);
	T_EQ(g_apsim.data_rx, 1);
	T_EQ(g_apsim.last_payload[8], 12);
	/* firmware crash: restart restores interface, station, keys */
	sk0 = g_fsm.set_keys;
	st0 = g_fsm.sta_states[IEEE80211_STA_AUTHORIZED];
	if0 = g_fsm.add_ifs;
	starts0 = g_fsm.starts;
	g_restart_starts = starts0 + 1;
	ieee80211_restart_hw(g_fsm.hw);
	T_ASSERT(wait_cond(c_restarted, 3000));
	T_EQ(g_fsm.starts, starts0 + 1);
	T_EQ(g_fsm.add_ifs, if0 + 1);
	T_EQ(g_fsm.sta_states[IEEE80211_STA_AUTHORIZED], st0 + 1);
	T_ASSERT(g_fsm.set_keys >= sk0 + 2);
	T_ASSERT(c_connected());
	T_ASSERT(netif_carrier_ok(g_dev) && !g_dev->dormant);
	g_apsim.data_rx = 0;
	sta_send_ip(plen, 13);
	run_ms(10);
	T_EQ(g_apsim.data_rx, 1);
	(void)f;
	t_deauth_by_us();
	g_fsm.hw_crypto = false;
}

/* WEP (software, and decrypted by the "hardware" with the IV and ICV
 * left in): the frame is decrypted in one piece, the IV moved out, the
 * ICV trimmed; a tampered one fails the ICV. */
static void wep_frame(u8 *f, int *n, const u8 *key, int plen, u8 fill,
		      u16 seq, bool encrypt)
{
	struct ieee80211_qos_hdr *h = (void *)f;
	int hl = (int)sizeof(*h);
	u8 *iv = f + hl, *data = iv + 4, rc4key[16];

	memset(f, 0, (size_t)hl);
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
				       IEEE80211_STYPE_QOS_DATA |
				       IEEE80211_FCTL_FROMDS |
				       IEEE80211_FCTL_PROTECTED);
	memcpy(h->addr1, g_dev->dev_addr, ETH_ALEN);
	memcpy(h->addr2, g_ap, ETH_ALEN);
	memcpy(h->addr3, g_host, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16((u16)(seq << 4));
	iv[0] = (u8)seq;
	iv[1] = 0x02;
	iv[2] = 0x03;
	iv[3] = 0; /* key 0 */
	mk_ip_payload(data, plen, fill);
	memcpy(rc4key, iv, 3);
	memcpy(rc4key + 3, key, 13);
	if (encrypt) {
		crypto_wep_encrypt(rc4key, 16, data, (size_t)plen);
	} else {
		/* the plain text with the ICV field the hardware checked */
		put_unaligned_le32(0xa5a5a5a5, data + plen);
	}
	*n = hl + 4 + plen + 4;
}

static void t_wep(void)
{
	static const u8 wk[13] = { 0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77,
				   0x78, 0x79, 0x7a, 0x7b, 0x7c, 0x7d };
	u8 f[1600];
	int n, plen = 1200;

	struct nlb b;
	struct nlattr *k;

	do_connect();
	/* (a WEP key has no sequence counter) */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	k = nlb_nest(&b, NL80211_ATTR_KEY);
	nlb_put(&b, NL80211_KEY_DATA, wk, 13);
	nlb_u32(&b, NL80211_KEY_CIPHER, WLAN_CIPHER_SUITE_WEP104);
	nlb_u8(&b, NL80211_KEY_IDX, 0);
	nlb_flag(&b, NL80211_KEY_DEFAULT);
	nlb_nest_end(&b, k);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
	authorize(true);
	netif_flush();
	wep_frame(f, &n, wk, plen, 3, 1100, true);
	sta_rx_raw(f, n, AP_FREQ, 0);
	check_rx_ip(plen - 8, 3);
	/* tampered: the ICV does not match */
	wep_frame(f, &n, wk, plen, 4, 1101, true);
	f[40] ^= 0x10;
	sta_rx_raw(f, n, AP_FREQ, 0);
	T_ASSERT(!netif_pop());
	/* decrypted by the "hardware", IV and ICV still in the frame */
	wep_frame(f, &n, wk, plen, 5, 1102, false);
	sta_rx_raw(f, n, AP_FREQ, RX_FLAG_DECRYPTED);
	check_rx_ip(plen - 8, 5);
	t_deauth_by_us();
}

/* Build an A-MSDU of `nsub' subframes (bodies 300 + 40 i bytes, IP
 * payloads with fill 60 + i) into pl; its length. */
static int mk_amsdu(u8 *pl, int nsub)
{
	int off = 0;

	for (int i = 0; i < nsub; i++) {
		u8 *sub = pl + off;
		int body = 300 + i * 40;

		memcpy(sub, g_dev->dev_addr, ETH_ALEN);
		memcpy(sub + 6, g_host, ETH_ALEN);
		put_unaligned_be16((u16)(body + 8), sub + 12);
		mk_ip_payload(sub + 14, body + 8, (u8)(60 + i));
		off += 14 + body + 8;
		if (i < nsub - 1)
			while (off & 3)
				pl[off++] = 0;
	}
	return off;
}

static void rx_status_init(sk_buff_t *skb, u32 flags)
{
	struct ieee80211_rx_status *st = IEEE80211_SKB_RXCB(skb);

	memset(st, 0, sizeof(*st));
	st->freq = AP_FREQ;
	st->band = AP_FREQ > 5000 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st->signal = -40;
	st->encoding = RX_ENC_LEGACY;
	st->rate_idx = AP_FREQ > 5000 ? 0 : 4;
	st->flag = flags;
}

/* A linear A-MSDU: the subframes are copied, the last one is the frame
 * itself (its buffer reused, no copy). */
static void t_amsdu_split_linear(void)
{
	static const u8 tk[16] = { 0xe0, 0xe1, 0xe2, 0xe3 };
	u8 f[2100], pl[2000];
	sk_buff_t *skb, *got[3];
	int n;

	g_fsm.hw_crypto = false;
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	netif_flush();
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_amsdu(pl, 3), true, 1200,
			  0, true, false, 0, false, NULL, false);
	skb = dev_alloc_skb((unsigned int)n + 64);
	T_ASSERT(skb);
	skb_put_data(skb, f, (unsigned int)n);
	rx_status_init(skb, 0);
	rcu_read_lock();
	ieee80211_rx_napi(g_fsm.hw, NULL, skb, NULL);
	rcu_read_unlock();
	for (int i = 0; i < 3; i++) {
		T_ASSERT((got[i] = skb_dequeue(&g_netif_rx)));
		T_ASSERT(!skb_is_nonlinear(got[i]));
		skb_queue_tail(&g_netif_rx, got[i]);
	}
	T_ASSERT(got[0] != skb && got[1] != skb);
	T_ASSERT(got[2] == skb); /* the last subframe is the frame */
	for (int i = 0; i < 3; i++)
		check_rx_ip(300 + i * 40, (u8)(60 + i));
	t_deauth_by_us();
}

/* An A-MSDU in a page fragment (the "hardware" decrypted it): every
 * subframe gets a copy of its first bytes and shares the page for the
 * rest -- no payload copy; the page goes when the last subframe does. */
static void t_amsdu_zero_copy(void)
{
	static const u8 tk[16] = { 0xf0, 0xf1, 0xf2, 0xf3 };
	u8 f[2100], pl[2000];
	struct page *pg;
	sk_buff_t *skb, *got[3];
	int n, hl = (int)sizeof(struct ieee80211_qos_hdr), refs0;

	g_fsm.hw_crypto = true;
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	netif_flush();
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_amsdu(pl, 3), false, 1300,
			  0, true, false, 0, false, NULL, false);
	((struct ieee80211_hdr *)f)->frame_control |=
		cpu_to_le16(IEEE80211_FCTL_PROTECTED);
	/* the 802.11 header in the linear part, the A-MSDU in a page */
	skb = dev_alloc_skb((unsigned int)hl + 64);
	T_ASSERT(skb);
	skb_put_data(skb, f, (unsigned int)hl);
	pg = dev_alloc_page();
	T_ASSERT(pg);
	memcpy((u8 *)page_address(pg) + 64, f + hl, (size_t)(n - hl));
	get_page(pg); /* ours, to watch the count */
	refs0 = page_ref_count(pg);
	skb_add_rx_frag(skb, 0, pg, 64, n - hl, PAGE_SIZE);
	rx_status_init(skb, RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED |
				    RX_FLAG_MIC_STRIPPED | RX_FLAG_PN_VALIDATED);
	rcu_read_lock();
	ieee80211_rx_napi(g_fsm.hw, NULL, skb, NULL);
	rcu_read_unlock();
	for (int i = 0; i < 3; i++) {
		struct skb_shared_info *sh;

		T_ASSERT((got[i] = skb_dequeue(&g_netif_rx)));
		sh = skb_shinfo(got[i]);
		/* Ethernet header + a few bytes linear, the rest the page */
		T_ASSERT(skb_is_nonlinear(got[i]));
		T_ASSERT(skb_headlen(got[i]) <= 14 + 32);
		T_EQ(sh->nr_frags, 1);
		T_ASSERT(skb_frag_page(&sh->frags[0]) == pg);
		skb_queue_tail(&g_netif_rx, got[i]);
	}
	/* the original frame is gone, the page lives on in the subframes */
	T_EQ(page_ref_count(pg), refs0 - 1 + 3);
	for (int i = 0; i < 3; i++)
		check_rx_ip(300 + i * 40, (u8)(60 + i));
	T_EQ(page_ref_count(pg), refs0 - 1);
	put_page(pg);
	t_deauth_by_us();
	g_fsm.hw_crypto = false;
}

/* ---- transmit: TCP's segments go out without a copy ----
 * A segment as TCP sends it: the payload in an skb on its retransmit
 * queue (payload-only, skb_header_release), a clone that gets the TCP/IP
 * and Ethernet headers pushed into the shared headroom and goes to the
 * device.  Returns true when the driver got the payload where TCP keeps
 * it (no copy); the payload TCP keeps must be intact either way. */
static bool tx_segment(int headroom, bool release, int plen, u8 fill)
{
	sk_buff_t *orig = skb_alloc_headroom((u32)headroom, (u32)plen);
	sk_buff_t *cl;
	u8 *p;
	bool same;

	T_ASSERT(orig);
	p = skb_append(orig, (u32)plen);
	for (int i = 0; i < plen; i++)
		p[i] = (u8)(fill + i);
	if (release)
		__skb_header_release(orig);
	T_ASSERT((cl = skb_clone(orig)));
	p = skb_push(cl, 40); /* IP + TCP (the content does not matter) */
	memset(p, 0, 40);
	p[0] = 0x45;
	p = skb_push(cl, ETH_HLEN);
	memcpy(p, g_host, ETH_ALEN);
	memcpy(p + 6, g_dev->dev_addr, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	cl->dev = g_dev;
	cl->protocol = ETH_P_IP;
	g_apsim.data_rx = 0;
	g_fsm.last_tx_head = NULL;
	g_dev->xmit(cl, g_dev);

	run_ms(10);
	T_EQ(g_apsim.data_rx, 1);
	T_EQ(g_apsim.last_payload_len, 8 + 40 + plen);
	for (int i = 0; i < plen; i++)
		if (g_apsim.last_payload[8 + 40 + i] != (u8)(fill + i) ||
		    orig->data[i] != (u8)(fill + i)) {
			T_ASSERT(0);
			break;
		}
	same = g_fsm.last_tx_head == orig->head;
	T_ASSERT(!skb_cloned(orig)); /* the clone is gone (TX status) */
	skb_put(orig);
	return same;
}

static void t_tx_nocopy(void)
{
	static const u8 tk[16] = { 0x90, 0x91, 0x92, 0x93 };
	struct ieee80211_local *local = g_local;
	int hdr = LL_MAX_HEADER + 60 + 20; /* what TCP reserves */
	unsigned long c0;

	/* the interface asks for its room; TCP's reserve covers it */
	T_EQ(g_dev->needed_headroom, local->tx_headroom + 40);
	T_ASSERT(LL_RESERVED_SPACE(g_dev) + 20 + 60 <= (u32)hdr);
	__set_bit(IEEE80211_HW_SUPPORTS_CLONED_SKBS, g_fsm.hw->flags);
	/* open: no copy */
	do_connect();
	authorize(true);
	c0 = local->tx_expand_skb_head_cloned + local->tx_expand_skb_head;
	T_ASSERT(tx_segment(hdr, true, 1400, 1));
	T_EQ(local->tx_expand_skb_head_cloned + local->tx_expand_skb_head, c0);
	/* a clone whose headers are shared (a tap's): copied */
	T_ASSERT(!tx_segment(hdr, false, 1400, 2));
	/* too little headroom: copied */
	T_ASSERT(!tx_segment(60, true, 1400, 3));
	/* a driver that may write the payload (no SUPPORTS_CLONED_SKBS) */
	__clear_bit(IEEE80211_HW_SUPPORTS_CLONED_SKBS, g_fsm.hw->flags);
	T_ASSERT(!tx_segment(hdr, true, 1400, 4));
	__set_bit(IEEE80211_HW_SUPPORTS_CLONED_SKBS, g_fsm.hw->flags);
	t_deauth_by_us();
	/* the key in the "hardware": no copy */
	g_fsm.hw_crypto = true;
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	c0 = local->tx_expand_skb_head_cloned + local->tx_expand_skb_head;
	T_ASSERT(tx_segment(hdr, true, 1400, 5));
	T_ASSERT(tx_segment(hdr, true, 600, 6));
	T_EQ(local->tx_expand_skb_head_cloned + local->tx_expand_skb_head, c0);
	t_deauth_by_us();
	g_fsm.hw_crypto = false;
	/* software encryption works in place: on a copy, TCP's payload
	 * stays plain text */
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	c0 = local->tx_expand_skb_head_cloned;
	T_ASSERT(!tx_segment(hdr, true, 1400, 7));
	T_EQ(local->tx_expand_skb_head_cloned, c0 + 1);
	t_deauth_by_us();
	__clear_bit(IEEE80211_HW_SUPPORTS_CLONED_SKBS, g_fsm.hw->flags);
}

/* A frame in pieces to send (a received frame forwarded): kept in pieces
 * for a driver with NETIF_F_SG, made linear for the others and for
 * software encryption. */
static void tx_pieces(int plen, u8 fill)
{
	sk_buff_t *skb = dev_alloc_skb(256);
	struct page *pg = dev_alloc_page();
	u8 *p;

	T_ASSERT(skb && pg);
	skb_reserve(skb, 200);
	p = skb_put(skb, ETH_HLEN + 20);
	memcpy(p, g_host, ETH_ALEN);
	memcpy(p + 6, g_dev->dev_addr, ETH_ALEN);
	p[12] = 0x08;
	p[13] = 0x00;
	memset(p + ETH_HLEN, 0, 20);
	p[ETH_HLEN] = 0x45;
	p = page_address(pg);
	for (int i = 0; i < plen; i++)
		p[100 + i] = (u8)(fill + i);
	skb_add_rx_frag(skb, 0, pg, 100, plen, PAGE_SIZE);
	skb->dev = g_dev;
	skb->protocol = ETH_P_IP;
	g_apsim.data_rx = 0;
	g_dev->xmit(skb, g_dev);
	run_ms(10);
	T_EQ(g_apsim.data_rx, 1);
	T_EQ(g_apsim.last_payload_len, 8 + 20 + plen);
	for (int i = 0; i < plen; i++)
		if (g_apsim.last_payload[8 + 20 + i] != (u8)(fill + i)) {
			T_ASSERT(0);
			break;
		}
}

static void t_tx_sg(void)
{
	static const u8 tk[16] = { 0x88, 0x89 };
	int nl0;

	g_fsm.hw_crypto = true;
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	/* a driver taking page fragments: the frame stays in pieces */
	g_sdata->vif.netdev_features |= NETIF_F_SG;
	nl0 = g_fsm.tx_nonlinear;
	tx_pieces(1000, 1);
	T_EQ(g_fsm.tx_nonlinear, nl0 + 1);
	/* without: made linear before the driver */
	g_sdata->vif.netdev_features &= ~(netdev_features_t)NETIF_F_SG;
	tx_pieces(1000, 2);
	T_EQ(g_fsm.tx_nonlinear, nl0 + 1);
	t_deauth_by_us();
	g_fsm.hw_crypto = false;
	/* software encryption: one private buffer */
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	g_sdata->vif.netdev_features |= NETIF_F_SG;
	tx_pieces(1000, 3);
	T_EQ(g_fsm.tx_nonlinear, nl0 + 1);
	g_sdata->vif.netdev_features &= ~(netdev_features_t)NETIF_F_SG;
	t_deauth_by_us();
}

/* Unencrypted data and A-MSDUs, both directions (nothing linearizes
 * them on the way: in pieces they reach the core). */
static void t_open_data(void)
{
	u8 f[2100], pl[2000];
	int n;

	do_connect();
	authorize(true);
	for (int r = 0; r < 64; r++) {
		int plen = 100 + r * 21;

		netif_flush();
		n = ap_build_data(f, g_dev->dev_addr, pl,
				  mk_ip_payload(pl, plen + 8, (u8)r), false,
				  (u16)(1400 + r), 0, false, false, 0, false,
				  NULL, false);
		sta_rx_raw(f, n, AP_FREQ, 0);
		check_rx_ip(plen, (u8)r);
	}
	for (int r = 0; r < 16; r++) {
		n = ap_build_data(f, g_dev->dev_addr, pl, mk_amsdu(pl, 3), false,
				  (u16)(1500 + r), 0, true, false, 0, false,
				  NULL, false);
		sta_rx_raw(f, n, AP_FREQ, 0);
		for (int i = 0; i < 3; i++)
			check_rx_ip(300 + i * 40, (u8)(60 + i));
	}
	data_both_ways(false, 4);
	t_deauth_by_us();
}

/* Drivers put radiotap data in front of the frame (iwlwifi, mt76, rtw89,
 * ath11k on every HE reception: RX_FLAG_RADIOTAP_HE/_HE_MU/_LSIG): the
 * stack skips it.  A reception without a PSDU goes to monitors only. */
static void sta_rx_rtap(const u8 *frame, int len, u32 flags,
			unsigned int rtap_len)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + rtap_len + 64);
	struct ieee80211_rx_status *st;

	T_ASSERT(skb);
	memset(skb_put(skb, rtap_len), 0x5a, rtap_len);
	skb_put_data(skb, frame, (unsigned int)len);
	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));
	st->freq = AP_FREQ;
	st->band = AP_FREQ > 5000 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st->signal = -40;
	st->encoding = RX_ENC_LEGACY;
	st->rate_idx = AP_FREQ > 5000 ? 0 : 4;
	st->flag = flags;
	ieee80211_rx_napi(g_fsm.hw, NULL, skb, NULL);
}

static void t_rx_radiotap_prefix(void)
{
	u8 f[2100], pl[2000];
	sk_buff_t *skb;
	struct ieee80211_rx_status *st;
	int n;

	do_connect();
	authorize(true);
	netif_flush();
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, 308, 7),
			  false, 1700, 0, false, false, 0, false, NULL, false);
	sta_rx_rtap(f, n, RX_FLAG_RADIOTAP_HE,
		    sizeof(struct ieee80211_radiotap_he));
	check_rx_ip(300, 7);
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, 408, 8),
			  false, 1701, 0, false, false, 0, false, NULL, false);
	sta_rx_rtap(f, n, RX_FLAG_RADIOTAP_HE | RX_FLAG_RADIOTAP_HE_MU |
			  RX_FLAG_RADIOTAP_LSIG,
		    sizeof(struct ieee80211_radiotap_he) +
		    sizeof(struct ieee80211_radiotap_he_mu) +
		    sizeof(struct ieee80211_radiotap_lsig));
	check_rx_ip(400, 8);
	/* no PSDU (iwlwifi's NDP reports): dropped, nothing received */
	skb = dev_alloc_skb(128);
	T_ASSERT(skb);
	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));
	st->freq = AP_FREQ;
	st->band = AP_FREQ > 5000 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st->encoding = RX_ENC_LEGACY;
	st->rate_idx = AP_FREQ > 5000 ? 0 : 4;
	st->flag = RX_FLAG_NO_PSDU;
	ieee80211_rx_napi(g_fsm.hw, NULL, skb, NULL);
	t_deauth_by_us();
}

static void t_beacon_loss(void)
{
	static const u8 tk[16] = { 0xc0 };

	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	/* the AP disappears: no beacons, no acks */
	g_apsim.on = false;
	T_EQ(wait_ev(g_events, NL80211_CMD_DEAUTHENTICATE, 8000, NULL, 0), 0);
	T_EQ(wait_ev(g_events, NL80211_CMD_DISCONNECT, 2000, NULL, 0), 0);
	T_ASSERT(wait_cond(c_disconnected, 1000));
	T_ASSERT(!netif_carrier_ok(g_dev));
	g_apsim.on = true;
}

/* Power save run by the driver (SUPPORTS_PS + SUPPORTS_DYNAMIC_PS, as
 * iwlwifi): allowed only while associated, authorized, with the AP's
 * beacon seen and no connection probe running. */
static bool c_ps_on(void)
{
	return g_sdata->vif.cfg.ps && g_fsm.ps_last;
}

static bool c_ps_off(void)
{
	return !g_sdata->vif.cfg.ps && !g_fsm.ps_last;
}

static void set_ps(bool on)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_POWER_SAVE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)g_dev->ifindex);
	nlb_u32(&b, NL80211_ATTR_PS_STATE,
		on ? NL80211_PS_ENABLED : NL80211_PS_DISABLED);
	T_EQ(nl_req(g_port, &b, NULL, NULL), 0);
}

static void t_ps_offload(void)
{
	static const u8 tk[16] = { 0xe0, 0xe1, 0xe2 };
	int n0;

	ieee80211_hw_set(g_fsm.hw, SUPPORTS_PS);
	ieee80211_hw_set(g_fsm.hw, SUPPORTS_DYNAMIC_PS);
	set_ps(true);
	g_fsm.ps_changes = 0;
	do_connect();
	/* associated, the port still closed: awake */
	T_ASSERT(!g_sdata->vif.cfg.ps);
	T_EQ(g_fsm.ps_changes, 0);
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	T_ASSERT(wait_cond(c_ps_on, 1000));
	/* beacons stop: the connection probe keeps the radio awake, the
	 * acknowledged probe ends it and power save comes back */
	g_apsim.beacons = false;
	T_ASSERT(wait_cond(c_ps_off, 3000));
	g_apsim.beacons = true;
	T_ASSERT(wait_cond(c_ps_on, 3000));
	T_ASSERT(c_connected());
	/* user space turns it off and on */
	set_ps(false);
	T_ASSERT(wait_cond(c_ps_off, 200));
	set_ps(true);
	T_ASSERT(wait_cond(c_ps_on, 200));
	/* gone with the connection */
	n0 = g_fsm.ps_changes;
	t_deauth_by_us();
	T_ASSERT(c_ps_off());
	T_EQ(g_fsm.ps_changes, n0 + 1);
	__clear_bit(IEEE80211_HW_SUPPORTS_PS, g_fsm.hw->flags);
	__clear_bit(IEEE80211_HW_SUPPORTS_DYNAMIC_PS, g_fsm.hw->flags);
}

/* The interface's IPv4 addresses for the driver's ARP filter: copied on
 * every change, the driver told only while associated; at association
 * with addresses, at disassociation (the list stays); more addresses
 * than the list holds: the first ones and the full count. */
static void t_arp_filter(void)
{
	static const u32 a1[] = { 0xc0a8010a }; /* 192.168.1.10 */
	static const u32 a2[] = { 0xc0a80114 }; /* 192.168.1.20 */
	static const u32 a6[] = { 0x0a000001, 0x0a000002, 0x0a000003,
				  0x0a000004, 0x0a000005, 0x0a000006 };
	struct ieee80211_vif_cfg *cfg = &g_sdata->vif.cfg;
	int n0;

	/* not associated: the list follows, the driver is not told */
	n0 = g_fsm.arp_changes;
	hn_set_inet_addrs(g_dev, a1, 1);
	T_EQ(cfg->arp_addr_cnt, 1);
	T_EQ(cfg->arp_addr_list[0], cpu_to_be32(a1[0]));
	T_EQ(g_fsm.arp_changes, n0);

	/* association: one report with the association and the list */
	do_connect();
	T_ASSERT(g_fsm.assoc_with_arp);
	T_EQ(g_fsm.arp_changes, n0 + 1);
	T_ASSERT(g_fsm.arp_assoc);
	T_EQ(g_fsm.arp_cnt, 1);
	T_EQ(g_fsm.arp_list[0], cpu_to_be32(a1[0]));

	/* another address: the old one goes (empty list), the new comes */
	hn_set_inet_addrs(g_dev, a2, 1);
	T_EQ(g_fsm.arp_changes, n0 + 3);
	T_EQ(g_fsm.arp_cnt, 1);
	T_EQ(g_fsm.arp_list[0], cpu_to_be32(a2[0]));

	/* six addresses: the first four, the count of all (a driver
	 * filters only while the count fits) */
	hn_set_inet_addrs(g_dev, a6, 6);
	T_EQ(cfg->arp_addr_cnt, 6);
	T_EQ(g_fsm.arp_cnt, 6);
	for (int i = 0; i < IEEE80211_BSS_ARP_ADDR_LIST_LEN; i++)
		T_EQ(g_fsm.arp_list[i], cpu_to_be32(a6[i]));

	/* disassociation: reported, the list stays */
	n0 = g_fsm.arp_changes;
	t_deauth_by_us();
	T_EQ(g_fsm.arp_changes, n0 + 1);
	T_ASSERT(!g_fsm.arp_assoc);
	T_EQ(cfg->arp_addr_cnt, 6);

	/* no addresses: the next association does not report the filter */
	hn_set_inet_addrs(g_dev, NULL, 0);
	T_EQ(cfg->arp_addr_cnt, 0);
	T_EQ(g_fsm.arp_changes, n0 + 1);
	do_connect();
	T_ASSERT(!g_fsm.assoc_with_arp);
	T_EQ(g_fsm.arp_changes, n0 + 1);
	n0 = g_fsm.arp_changes;
	t_deauth_by_us();
	T_EQ(g_fsm.arp_changes, n0);
}

/* A domain without the AP's channel: the station stays connected for
 * the grace period, then the wireless core disconnects it through
 * net80211 (a deauthentication to the AP). */
static void t_reg_enforce_sta(void)
{
	struct ieee80211_regdomain *rd;
	u8 ev[2048];

	do_connect();
	rd = kzalloc(struct_size(rd, reg_rules, 1), GFP_KERNEL);
	T_ASSERT(rd);
	rd->n_reg_rules = 1;
	rd->alpha2[0] = 'Z';
	rd->alpha2[1] = 'Z';
	rd->reg_rules[0].freq_range.start_freq_khz = MHZ_TO_KHZ(2402);
	rd->reg_rules[0].freq_range.end_freq_khz = MHZ_TO_KHZ(2422);
	rd->reg_rules[0].freq_range.max_bandwidth_khz = MHZ_TO_KHZ(20);
	rd->reg_rules[0].power_rule.max_eirp = DBM_TO_MBM(20);
	rtnl_lock();
	T_EQ(reg_set_rd_user(rd), 0);
	rtnl_unlock();
	kfree(rd);
	T_ASSERT(ieee80211_get_channel(g_local->hw.wiphy, AP_FREQ)->flags &
		 IEEE80211_CHAN_DISABLED);
	T_ASSERT(cfg80211_reg_check_pending());
	run_ms(50);
	T_ASSERT(g_sdata->vif.cfg.assoc);
	g_apsim.deauth_rx = 0;
	hn_drain(g_events);
	cfg80211_reg_check_expire();
	T_EQ(wait_ev(g_events, NL80211_CMD_DISCONNECT, 2000, ev, sizeof(ev)), 0);
	T_ASSERT(wait_cond(c_disconnected, 1000));
	run_ms(10);
	T_EQ(g_apsim.deauth_rx, 1);
	/* back to the world domain; nothing left to enforce */
	rtnl_lock();
	T_EQ(regulatory_hint_user("00", NL80211_USER_REG_HINT_USER), 0);
	rtnl_unlock();
	cfg80211_reg_run_pending();
	T_ASSERT(!(ieee80211_get_channel(g_local->hw.wiphy, AP_FREQ)->flags &
		   IEEE80211_CHAN_DISABLED));
	cfg80211_reg_check_expire();
	T_ASSERT(!g_sdata->vif.cfg.assoc);
}

static void t_skb_expand(void)
{
	sk_buff_t *skb = skb_alloc_headroom(8, 100);
	sk_buff_t *cl;
	u8 *p;

	T_ASSERT(skb);
	p = skb_append(skb, 100);
	for (int i = 0; i < 100; i++)
		p[i] = (u8)i;
	cl = skb_clone(skb);
	T_ASSERT(cl);
	/* shared data, short headroom: the same header gets a new area */
	T_EQ(skb_expand_head_inplace(skb, 64, 3000), 0);
	T_ASSERT(skb_headroom(skb) >= 64 && skb_tailroom(skb) >= 3000);
	T_ASSERT(!skb_cloned(skb));
	for (int i = 0; i < 100; i++)
		T_EQ(skb->data[i], i);
	skb->data[0] = 0xee;
	T_EQ(cl->data[0], 0); /* the clone kept the old data */
	/* twice */
	T_EQ(skb_expand_head_inplace(skb, 200, 4000), 0);
	T_EQ(skb->data[1], 1);
	skb_put(cl);
	skb_put(skb);
	/* a clone header that moves */
	skb = skb_alloc_headroom(0, 50);
	skb_append(skb, 50);
	cl = skb_clone(skb);
	T_EQ(skb_expand_head_inplace(cl, 32, 0), 0);
	T_ASSERT(skb_headroom(cl) >= 32);
	skb_put(skb);
	skb_put(cl);
}

/* ===========================================================================
 * Group n80211-rc
 * ======================================================================== */

static u32 rc_nominal(const struct ieee80211_tx_rate *r)
{
	static const u16 ht20[8] = { 65, 130, 195, 260, 390, 520, 585, 650 };

	if (r->flags & IEEE80211_TX_RC_MCS) {
		u32 v = ht20[r->idx % 8] * (u32)(r->idx / 8 + 1);

		if (r->flags & IEEE80211_TX_RC_40_MHZ_WIDTH)
			v = v * 135 / 65;
		if (r->flags & IEEE80211_TX_RC_SHORT_GI)
			v = v * 10 / 9;
		return v;
	}
	return fsm_rates[r->idx].bitrate;
}

static void t_rate_control(void)
{
	static const u8 peer[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0xcc };
	struct ieee80211_supported_band *sband = &fsm_b2;
	struct sta_info *sta;
	struct ieee80211_tx_rate best;
	int i, nrates;
	u32 limit = 700; /* 70 Mbit/s: what the "channel" carries */
	bool own_chan = false;

	/* a station with HT (2 streams, SGI 20) on our channel */
	wiphy_lock(g_fsm.hw->wiphy);
	if (!rcu_access_pointer(g_sdata->vif.bss_conf.chanctx_conf)) {
		own_chan = true;
		struct ieee80211_chan_req req = {};

		cfg80211_chandef_create(&req.oper, &fsm_ch2[AP_CHAN - 1],
					NL80211_CHAN_HT20);
		T_EQ(ieee80211_link_use_channel(&g_sdata->deflink, &req,
						IEEE80211_CHANCTX_SHARED), 0);
	}
	sta = sta_info_alloc(g_sdata, peer, GFP_KERNEL);
	T_ASSERT(sta);
	sta->sta.deflink.ht_cap = sband->ht_cap;
	sta->sta.deflink.ht_cap.cap = IEEE80211_HT_CAP_SGI_20;
	sta->sta.deflink.bandwidth = IEEE80211_STA_RX_BW_20;
	T_EQ(sta_info_insert(sta), 0);
	rate_control_rate_init(&sta->deflink);
	wiphy_unlock(g_fsm.hw->wiphy);

	for (i = 0; i < 60000; i++) {
		sk_buff_t *skb = dev_alloc_skb(64);
		struct ieee80211_tx_info *info;
		struct ieee80211_tx_rate_control txrc = {};
		struct ieee80211_hdr *h;
		struct ieee80211_tx_status st = {};
		int k, last = -1;
		bool ok = false;

		T_ASSERT(skb);
		h = skb_put_zero(skb, 26);
		h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
					       IEEE80211_STYPE_QOS_DATA);
		memcpy(h->addr1, peer, ETH_ALEN);
		info = IEEE80211_SKB_CB(skb);
		memset(info, 0, sizeof(*info));
		txrc.hw = g_fsm.hw;
		txrc.sband = sband;
		txrc.skb = skb;
		txrc.bss_conf = &g_sdata->vif.bss_conf;
		txrc.rate_idx_mask = ~0u;
		rcu_read_lock();
		rate_control_get_rate(g_sdata, sta, &txrc);
		rcu_read_unlock();
		/* every rate the algorithm picks exists */
		for (k = 0; k < IEEE80211_TX_MAX_RATES; k++) {
			struct ieee80211_tx_rate *r = &info->control.rates[k];

			if (r->idx < 0)
				break;
			if (r->flags & IEEE80211_TX_RC_MCS)
				T_ASSERT(r->idx < 16);
			else
				T_ASSERT(r->idx < sband->n_bitrates);
			T_ASSERT(r->count > 0);
		}
		/* the channel: rates up to the limit work 95%, faster ones 5% */
		memcpy(info->status.rates, info->control.rates,
		       sizeof(info->status.rates));
		for (k = 0; k < IEEE80211_TX_MAX_RATES && !ok; k++) {
			struct ieee80211_tx_rate *r = &info->status.rates[k];
			int tries;

			if (r->idx < 0)
				break;
			for (tries = 1; tries <= r->count; tries++) {
				u32 p = rc_nominal(r) <= limit ? 95 : 5;

				if (trand() % 100 < p) {
					ok = true;
					break;
				}
			}
			if (ok)
				r->count = (u8)tries;
			last = k;
		}
		for (k = last + 1; k < IEEE80211_TX_MAX_RATES; k++)
			info->status.rates[k].idx = -1;
		info->flags = ok ? IEEE80211_TX_STAT_ACK : 0;
		st.sta = &sta->sta;
		st.info = info;
		st.skb = skb;
		rcu_read_lock();
		rate_control_tx_status(g_local, &st);
		rcu_read_unlock();
		skb_free(skb);
	}
	nrates = n80211_minstrel_best(&sta->sta, &best);
	T_ASSERT(nrates > 12);
	kprintf("  minstrel: %d rates, best %s %d (%u00 kbit/s nominal)\n",
		nrates, best.flags & IEEE80211_TX_RC_MCS ? "MCS" : "legacy",
		best.idx, rc_nominal(&best));
	T_ASSERT(rc_nominal(&best) <= limit);
	T_ASSERT(rc_nominal(&best) >= limit * 7 / 10);
	wiphy_lock(g_fsm.hw->wiphy);
	T_EQ(sta_info_destroy_addr(g_sdata, peer), 0);
	/* the channel goes back: the MLME of later tests picks its own */
	if (own_chan)
		ieee80211_link_release_channel(&g_sdata->deflink);
	wiphy_unlock(g_fsm.hw->wiphy);
}

/* ===========================================================================
 * Group n80211-fuzz
 * ======================================================================== */

static void t_fuzz_rx(void)
{
	static const u8 tk[16] = { 0xd0, 0xd1 };
	static const u8 bcast[ETH_ALEN] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	u8 f[700];
	/* (in pieces: fewer, each costs pages) */
	int iters = g_rx_nl ? 50000 : 200000;

	t_scan();
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	g_netif_keep = false;
	for (int i = 0; i < iters; i++) {
		int len = (int)(trand() % 600);
		u16 fc;
		u32 flags = 0;
		u32 r = trand();

		for (int k = 0; k < len; k++)
			f[k] = (u8)trand();
		if (len >= 24) {
			struct ieee80211_hdr *h = (void *)f;
			static const u16 types[] = {
				IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA,
				IEEE80211_FTYPE_DATA | IEEE80211_STYPE_DATA,
				IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_NULLFUNC,
				IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_BEACON,
				IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_PROBE_RESP,
				IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION,
				IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH,
				IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_RESP,
				IEEE80211_FTYPE_CTL | IEEE80211_STYPE_BACK_REQ,
			};

			fc = types[r % ARRAY_SIZE(types)];
			fc |= (u16)(trand() & (IEEE80211_FCTL_FROMDS |
					       IEEE80211_FCTL_MOREFRAGS |
					       IEEE80211_FCTL_RETRY |
					       IEEE80211_FCTL_PROTECTED |
					       IEEE80211_FCTL_TODS));
			if ((trand() & 7) == 0)
				fc = (u16)trand(); /* anything */
			h->frame_control = cpu_to_le16(fc);
			memcpy(h->addr1, (r & 0x100) ? bcast : g_dev->dev_addr,
			       ETH_ALEN);
			if (r & 0x200)
				memcpy(h->addr2, g_ap, ETH_ALEN);
			if (r & 0x400)
				memcpy(h->addr3, g_ap, ETH_ALEN);
			/* the AP must not tell us goodbye by chance */
			if (ieee80211_is_deauth(h->frame_control) ||
			    ieee80211_is_disassoc(h->frame_control))
				h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA);
		}
		if (r & 0x800)
			flags |= RX_FLAG_DECRYPTED;
		if (r & 0x1000)
			flags |= RX_FLAG_IV_STRIPPED | RX_FLAG_MIC_STRIPPED;
		if (r & 0x2000)
			flags |= RX_FLAG_PN_VALIDATED | RX_FLAG_DUP_VALIDATED;
		if (r & 0x4000)
			flags |= RX_FLAG_MMIC_ERROR;
		sta_rx_raw(f, len, AP_FREQ, flags);
		if ((i & 1023) == 0) {
			run_ms(5);
			skb_queue_purge(&g_netif_rx);
		}
	}
	run_ms(50);
	g_netif_keep = true;
	netif_flush();
	kprintf("  rx fuzz: %d frames, %lld delivered, %lld dropped\n", iters,
		(long long)atomic64_read(&n80211_stats.rx_delivered),
		(long long)atomic64_read(&n80211_stats.rx_dropped));
	/* still usable afterwards (or cleanly disconnected) */
	if (c_connected())
		t_deauth_by_us();
}

static void t_fuzz_elems(void)
{
	u8 buf[700];
	struct ieee80211_conn_settings conn;
	struct cfg80211_chan_def cd;

	for (int i = 0; i < 200000; i++) {
		int len = (int)(trand() % sizeof(buf));
		struct ieee802_11_elems *e;
		int pos = 0;

		/* mostly well-formed element headers with random bodies */
		while (pos < len) {
			static const u8 ids[] = {
				WLAN_EID_SSID, WLAN_EID_SUPP_RATES,
				WLAN_EID_HT_CAPABILITY, WLAN_EID_HT_OPERATION,
				WLAN_EID_VHT_CAPABILITY, WLAN_EID_VHT_OPERATION,
				WLAN_EID_EXTENSION, WLAN_EID_VENDOR_SPECIFIC,
				WLAN_EID_TIM, WLAN_EID_CHANNEL_SWITCH,
				WLAN_EID_EXT_CHANSWITCH_ANN,
				WLAN_EID_CHANNEL_SWITCH_WRAPPER,
				WLAN_EID_ERP_INFO, WLAN_EID_RSN,
			};
			int el = (int)(trand() % 40);

			buf[pos] = (trand() & 3) ? ids[trand() % ARRAY_SIZE(ids)] :
						   (u8)trand();
			if (pos + 1 < len)
				buf[pos + 1] = (trand() & 7) ? (u8)el : (u8)trand();
			for (int k = 2; k < 2 + el && pos + k < len; k++)
				buf[pos + k] = (u8)trand();
			if (buf[pos] == WLAN_EID_EXTENSION && pos + 2 < len) {
				static const u8 ext[] = {
					WLAN_EID_EXT_HE_CAPABILITY,
					WLAN_EID_EXT_HE_OPERATION,
					WLAN_EID_EXT_EHT_CAPABILITY,
					WLAN_EID_EXT_EHT_OPERATION,
					WLAN_EID_EXT_HE_6GHZ_CAPA,
				};

				buf[pos + 2] = ext[trand() % ARRAY_SIZE(ext)];
			}
			pos += 2 + el;
		}
		e = ieee802_11_parse_elems(buf, (size_t)len, (i & 1), NULL);
		T_ASSERT(e);
		/* what the MLME derives from them must stay sane */
		conn.mode = IEEE80211_CONN_MODE_EHT;
		conn.bw_limit = IEEE80211_CONN_BW_LIMIT_320;
		if (!ieee80211_chandef_from_elems_sdata(g_sdata, g_local,
							&fsm_ch5[i % 4], e,
							&conn, &cd))
			T_ASSERT(cfg80211_chandef_valid(&cd));
		kfree(e);
	}
}

static void t_fuzz_radiotap(void)
{
	u8 buf[256];

	for (int i = 0; i < 200000; i++) {
		struct ieee80211_radiotap_iterator it;
		int len = 8 + (int)(trand() % 200), n = 0, ret;
		u16 rtlen;

		for (int k = 0; k < len; k++)
			buf[k] = (u8)trand();
		buf[0] = (trand() & 15) ? 0 : (u8)trand();
		rtlen = (u16)((trand() & 3) ? len : trand() % 300);
		put_unaligned_le16(rtlen, buf + 2);
		ret = ieee80211_radiotap_iterator_init(&it, (void *)buf, len,
						       NULL);
		if (ret)
			continue;
		while (!(ret = ieee80211_radiotap_iterator_next(&it))) {
			T_ASSERT(it.this_arg >= buf);
			T_ASSERT(it.this_arg + it.this_arg_size <= buf + rtlen);
			if (++n > 2000)
				break;
		}
		T_ASSERT(ret == -ENOENT || ret == -EINVAL || n > 2000);
	}
	/* a known header: TSFT, FLAGS, RATE, CHANNEL, DBM_ANTSIGNAL */
	{
		static const u8 rt[] = {
			0x00, 0x00, 0x18, 0x00, 0x2f, 0x00, 0x00, 0x00,
			1, 2, 3, 4, 5, 6, 7, 8, /* TSFT */
			0x10, /* FLAGS (FCS) */
			0x02, /* RATE */
			0x6c, 0x09, 0xa0, 0x00, /* CHANNEL 2412 */
			0xd8, /* -40 dBm */
			0x00,
		};
		struct ieee80211_radiotap_iterator it;
		int seen = 0;

		memcpy(buf, rt, sizeof(rt));
		T_EQ(ieee80211_radiotap_iterator_init(&it, (void *)buf,
						      sizeof(rt), NULL), 0);
		while (!ieee80211_radiotap_iterator_next(&it)) {
			seen |= BIT(it.this_arg_index);
			if (it.this_arg_index == IEEE80211_RADIOTAP_CHANNEL)
				T_EQ(get_unaligned_le16(it.this_arg), 2412);
			if (it.this_arg_index == IEEE80211_RADIOTAP_DBM_ANTSIGNAL)
				T_EQ((s8)*it.this_arg, -40);
		}
		T_EQ(seen, 0x2f);
	}
}

/* ===========================================================================
 * Group n80211-perf
 * ======================================================================== */

static void perf_rx(bool encrypt, const char *what)
{
	enum { BATCH = 512, PLEN = 1500 };
	static u8 frames[BATCH][1600];
	static int lens[BATCH];
	u8 pl[1600];
	unsigned long long ns = 0;
	int total = 0, before = g_netif_count;

	g_netif_keep = false;
	for (int rnd = 0; rnd < 20; rnd++) {
		unsigned long long t0;

		for (int i = 0; i < BATCH; i++)
			lens[i] = ap_build_data(frames[i], g_dev->dev_addr, pl,
						mk_ip_payload(pl, PLEN, 1),
						encrypt,
						(u16)(rnd * BATCH + i), 0,
						false, false, 0, false, NULL,
						false);
		t0 = h_now_ns();
		for (int i = 0; i < BATCH; i++)
			sta_rx_raw(frames[i], lens[i], AP_FREQ, 0);
		ns += h_now_ns() - t0;
		total += BATCH;
	}
	T_EQ(g_netif_count - before, total);
	g_netif_keep = true;
	kprintf("  perf rx %-10s %d frames of %d bytes: %llu ns/frame, %llu frames/s, %llu Mbit/s\n",
		what, total, PLEN, ns / (unsigned long long)total,
		(unsigned long long)total * 1000000000ULL / (ns ? ns : 1),
		(unsigned long long)total * PLEN * 8ULL * 1000ULL / (ns ? ns : 1));
}

static void perf_tx(const char *what)
{
	enum { N = 20000, PLEN = 1500 };
	unsigned long long t0, ns;
	int tx0 = g_fsm.tx_frames;

	g_fsm.perf = true;
	t0 = h_now_ns();
	for (int i = 0; i < N; i++)
		sta_send_ip(PLEN, (u8)i);
	ns = h_now_ns() - t0;
	g_fsm.perf = false;
	T_EQ(g_fsm.tx_frames - tx0, N);
	kprintf("  perf tx %-10s %d frames of %d bytes: %llu ns/frame, %llu frames/s, %llu Mbit/s\n",
		what, N, PLEN, ns / N, (unsigned long long)N * 1000000000ULL / ns,
		(unsigned long long)N * PLEN * 8ULL * 1000ULL / ns);
}

static void t_perf(void)
{
	static const u8 tk[16] = { 0xe0, 0xe1 };

	t_scan();
	do_connect();
	/* open network: the port authorized without keys (fast path) */
	authorize(true);
	perf_rx(false, "open");
	perf_tx("open");
	new_key(g_ap, 0, WLAN_CIPHER_SUITE_CCMP, tk, 16, false);
	ap_set_ptk(WLAN_CIPHER_SUITE_CCMP, tk, 16);
	perf_rx(true, "sw-ccmp");
	perf_tx("sw-ccmp");
	t_deauth_by_us();
}

/* ===========================================================================
 * Group n80211-agg: A-MPDU transmit sessions
 * ======================================================================== */

static const u8 agg_tk[16] = { 0xd0, 0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
			       0xd8, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf };

static struct sta_info *agg_sta(void)
{
	struct sta_info *sta;

	rcu_read_lock();
	sta = sta_info_get(g_sdata, g_ap);
	rcu_read_unlock();
	return sta;
}

static struct tid_ampdu_tx *agg_tid0(void)
{
	struct sta_info *sta = agg_sta();

	return sta ? rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]) : NULL;
}

static bool c_agg_oper(void)
{
	struct tid_ampdu_tx *t = agg_tid0();

	return t && test_bit(HT_AGG_STATE_OPERATIONAL, &t->state);
}

static bool c_agg_gone(void)
{
	struct sta_info *sta = agg_sta();

	return sta && !rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]) &&
	       !READ_ONCE(sta->ampdu_mlme.tid_start_tx[0]);
}

static int agg_txq_stopped(void)
{
	struct sta_info *sta = agg_sta();

	if (!sta || !sta->sta.txq[0])
		return -1;
	return test_bit(IEEE80211_TXQ_STOP, &to_txq_info(sta->sta.txq[0])->flags);
}

/* sessions on, the AP accepts with a window of 32 and A-MSDU support */
static void agg_reset(int start_ret)
{
	memset(g_fsm.agg_act, 0, sizeof(g_fsm.agg_act));
	g_fsm.agg = true;
	g_fsm.agg_start_ret = start_ret;
	g_fsm.qos_tx = g_fsm.qos_ampdu_tx = 0;
	g_fsm.fail_ampdu_next = false;
	__clear_bit(IEEE80211_HW_TX_AMPDU_SETUP_IN_HW, g_fsm.hw->flags);
	g_apsim.addba_req = g_apsim.delba_rx = g_apsim.bar_rx = 0;
	g_apsim.addba_answer = true;
	g_apsim.addba_status = WLAN_STATUS_SUCCESS;
	g_apsim.addba_resp_buf = 32;
	g_apsim.addba_resp_timeout = 0;
	g_apsim.addba_resp_amsdu = true;
}

static void agg_off(void)
{
	g_fsm.agg = false;
	__set_bit(IEEE80211_HW_TX_AMPDU_SETUP_IN_HW, g_fsm.hw->flags);
}

static void agg_connect(void)
{
	do_connect();
	do_handshake(WLAN_CIPHER_SUITE_CCMP, agg_tk, 16);
}

/* explicit start (as a driver's rate control does) up to OPERATIONAL */
static void agg_up(void)
{
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), 0);
	T_ASSERT(wait_cond(c_agg_oper, 1000));
	T_EQ(agg_txq_stopped(), 0);
}

static void agg_send(int n, u8 fill)
{
	for (int i = 0; i < n; i++)
		sta_send_ip(300, (u8)(fill + i));
	run_ms(10);
}

static void t_agg_accept(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	agg_up();
	T_EQ(g_apsim.addba_req, 1);
	T_EQ(g_apsim.addba_tid, 0);
	T_EQ(g_apsim.addba_buf, IEEE80211_MAX_AMPDU_BUF_HT);
	T_EQ(g_apsim.addba_ssn, g_fsm.agg_start_ssn);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_START], 1);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_OPERATIONAL], 1);
	T_EQ(g_fsm.agg_oper_buf, 32);
	T_ASSERT(g_fsm.agg_oper_amsdu);
	/* the frames of the TID now go out as A-MPDU, numbered from the
	 * session's start */
	g_apsim.data_rx = 0;
	agg_send(3, 1);
	T_EQ(g_apsim.data_rx, 3);
	T_EQ(g_fsm.qos_ampdu_tx, 3);
	T_EQ(g_fsm.qos_min_ampdu_sn, g_apsim.addba_ssn);
	T_ASSERT(g_fsm.qos_last_ampdu);
	/* a second start for the TID is refused */
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), -EAGAIN);
	/* no TID beyond the 16 */
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 16, 0), -EINVAL);
	t_deauth_by_us();
}

static void t_agg_delay(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_DELAY_ADDBA);
	agg_connect();
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), 0);
	run_ms(30);
	/* the driver drains its queue first: no ADDBA yet; the TID's
	 * frames keep going out, without A-MPDU (nothing is held back) */
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_START], 1);
	T_EQ(g_apsim.addba_req, 0);
	T_EQ(agg_txq_stopped(), 0);
	g_apsim.data_rx = 0;
	g_fsm.qos_tx = g_fsm.qos_ampdu_tx = 0;
	agg_send(2, 1);
	T_EQ(g_apsim.data_rx, 2);
	T_EQ(g_fsm.qos_tx, 2);
	T_EQ(g_fsm.qos_ampdu_tx, 0);
	/* the driver is ready */
	ieee80211_start_tx_ba_cb_irqsafe(g_fsm.vif, g_ap, 0);
	T_ASSERT(wait_cond(c_agg_oper, 1000));
	run_ms(10);
	T_EQ(g_apsim.addba_req, 1);
	g_apsim.data_rx = 0;
	g_fsm.qos_tx = g_fsm.qos_ampdu_tx = 0;
	agg_send(2, 20);
	T_EQ(g_apsim.data_rx, 2);
	T_EQ(g_fsm.qos_ampdu_tx, 2);
	/* (numbered at or after the session's start) */
	T_ASSERT(!ieee80211_sn_less(g_fsm.qos_min_ampdu_sn, g_apsim.addba_ssn));
	t_deauth_by_us();
}

static void t_agg_refused(void)
{
	agg_reset(0);
	g_apsim.addba_status = WLAN_STATUS_REQUEST_DECLINED;
	agg_connect();
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), 0);
	T_ASSERT(wait_cond(c_agg_gone, 1000));
	run_ms(10);
	T_EQ(g_apsim.addba_req, 1);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_CONT], 1);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_OPERATIONAL], 0);
	T_EQ(g_apsim.delba_rx, 0); /* a refusal needs no DELBA */
	T_EQ(agg_txq_stopped(), 0);
	T_EQ(agg_sta()->ampdu_mlme.addba_req_num[0], 1);
	/* plain frames flow */
	g_apsim.data_rx = 0;
	sta_send_ip(200, 3);
	run_ms(5);
	T_EQ(g_apsim.data_rx, 1);
	/* the peer keeps refusing: after the quick attempts the requests
	 * are spread out, then given up */
	for (int i = 0; i < 6; i++) {
		ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0);
		T_ASSERT(wait_cond(c_agg_gone, 1000));
	}
	T_ASSERT(g_apsim.addba_req <= 1 + 3 + 1);
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), -EBUSY);
	t_deauth_by_us();
}

static void t_agg_no_answer(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	g_apsim.addba_answer = false;
	agg_connect();
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), 0);
	run_ms(100);
	T_EQ(g_apsim.addba_req, 1);
	T_ASSERT(agg_tid0());
	/* while the ADDBA waits for its answer the TID's frames go out
	 * (without A-MPDU): an AP that never answers stalls nothing */
	T_EQ(agg_txq_stopped(), 0);
	g_apsim.data_rx = 0;
	g_fsm.qos_tx = g_fsm.qos_ampdu_tx = 0;
	agg_send(3, 1);
	T_EQ(g_apsim.data_rx, 3);
	T_EQ(g_fsm.qos_ampdu_tx, 0);
	/* the response timer (one second) ends it; we tell the peer */
	T_ASSERT(wait_cond(c_agg_gone, 2000));
	run_ms(10);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_CONT], 1);
	T_EQ(g_apsim.delba_rx, 1);
	T_ASSERT(g_apsim.delba_params & IEEE80211_DELBA_PARAM_INITIATOR_MASK);
	T_EQ(g_apsim.delba_reason, WLAN_REASON_QSTA_NOT_USE);
	T_EQ(agg_txq_stopped(), 0);
	/* and after it */
	g_apsim.data_rx = 0;
	agg_send(2, 20);
	T_EQ(g_apsim.data_rx, 2);
	t_deauth_by_us();
}

static void t_agg_peer_delba(void)
{
	u8 body[6];

	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	agg_up();
	/* the recipient ends the agreement */
	body[0] = WLAN_CATEGORY_BACK;
	body[1] = WLAN_ACTION_DELBA;
	put_unaligned_le16(0 << 11 | 0 << 12, body + 2);
	put_unaligned_le16(WLAN_REASON_QSTA_LEAVE_QBSS, body + 4);
	g_apsim.addba_answer = false; /* no new session meanwhile */
	ap_send_mgmt(IEEE80211_STYPE_ACTION, g_dev->dev_addr, body, 6);
	T_ASSERT(wait_cond(c_agg_gone, 1000));
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_CONT], 1);
	T_EQ(g_apsim.delba_rx, 0); /* the peer ended it: no DELBA back */
	g_fsm.qos_ampdu_tx = 0;
	sta_send_ip(100, 9);
	run_ms(5);
	T_ASSERT(!g_fsm.qos_last_ampdu);
	T_EQ(g_fsm.qos_ampdu_tx, 0);
	t_deauth_by_us();
}

static void t_agg_local_stop(void)
{
	agg_reset(0);
	agg_connect();
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 0, 0), 0);
	run_ms(30);
	/* return value 0: ADDBA right away, the driver confirms later */
	T_EQ(g_apsim.addba_req, 1);
	T_ASSERT(!c_agg_oper());
	ieee80211_start_tx_ba_cb_irqsafe(g_fsm.vif, g_ap, 0);
	T_ASSERT(wait_cond(c_agg_oper, 1000));
	/* the driver (rate scaling) ends it */
	g_apsim.addba_answer = false;
	T_EQ(ieee80211_stop_tx_ba_session(&agg_sta()->sta, 0), 0);
	T_ASSERT(wait_cond(c_agg_gone, 1000));
	run_ms(10);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_CONT], 1);
	T_EQ(g_apsim.delba_rx, 1);
	T_EQ(g_apsim.delba_params,
	     IEEE80211_DELBA_PARAM_INITIATOR_MASK | 0 << 12);
	T_EQ(ieee80211_stop_tx_ba_session(&agg_sta()->sta, 0), -ENOENT);
	t_deauth_by_us();
}

static void t_agg_timeout(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	g_apsim.addba_resp_timeout = 50; /* TUs */
	agg_connect();
	agg_up();
	/* traffic keeps it */
	for (int i = 0; i < 6; i++) {
		sta_send_ip(100, (u8)i);
		run_ms(20);
	}
	T_ASSERT(c_agg_oper());
	/* idle: gone after the timeout, with a DELBA */
	g_apsim.addba_answer = false;
	T_ASSERT(wait_cond(c_agg_gone, 1000));
	run_ms(10);
	T_EQ(g_apsim.delba_rx, 1);
	t_deauth_by_us();
}

static void t_agg_bar(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	agg_up();
	g_fsm.fail_ampdu_next = true;
	sta_send_ip(100, 1);
	run_ms(20);
	T_EQ(g_apsim.bar_rx, 1);
	T_EQ(g_apsim.bar_ssn, (u16)((g_fsm.qos_last_sn + 1) & 0xfff));
	t_deauth_by_us();
}

static void t_agg_restart(void)
{
	int starts0;

	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	agg_up();
	starts0 = g_fsm.starts;
	g_restart_starts = starts0 + 1;
	g_apsim.addba_answer = false;
	ieee80211_restart_hw(g_fsm.hw);
	T_ASSERT(wait_cond(c_restarted, 3000));
	T_EQ(g_fsm.starts, starts0 + 1);
	/* the firmware forgot the session: it is ended on both sides */
	T_ASSERT(wait_cond(c_agg_gone, 1000));
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_CONT], 1);
	run_ms(10);
	T_EQ(g_apsim.delba_rx, 1);
	T_EQ(agg_txq_stopped(), 0);
	/* and a new one comes up */
	g_apsim.addba_answer = true;
	agg_up();
	g_apsim.data_rx = 0;
	agg_send(2, 40);
	T_EQ(g_apsim.data_rx, 2);
	T_ASSERT(g_fsm.qos_last_ampdu);
	t_deauth_by_us();
}

static void t_agg_sta_gone(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	agg_up();
	/* also one in the middle of its set-up on another TID */
	g_apsim.addba_answer = false;
	T_EQ(ieee80211_start_tx_ba_session(&agg_sta()->sta, 1, 0), 0);
	run_ms(20);
	t_deauth_by_us();
	run_ms(20);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_FLUSH], 2);
	T_ASSERT(!agg_sta());
}

/* The connection ends with sessions in both directions: the driver hears
 * of their end while it still knows the station, so the frame it holds
 * for the reordering reaches the network layer. */
static void t_agg_rx_sta_gone(void)
{
	u8 body[9], f[700], pl[600];
	int n;

	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	agg_up();
	g_fsm.rx_agg = true;
	body[0] = WLAN_CATEGORY_BACK;
	body[1] = WLAN_ACTION_ADDBA_REQ;
	body[2] = 7; /* token */
	put_unaligned_le16(1 << 1 | 0 << 2 | 64 << 6, body + 3);
	put_unaligned_le16(0, body + 5);
	put_unaligned_le16(700 << 4, body + 7);
	ap_send_mgmt(IEEE80211_STYPE_ACTION, g_dev->dev_addr, body, 9);
	run_ms(20);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_RX_START], 1);
	T_ASSERT(test_bit(0, agg_sta()->ampdu_mlme.agg_session_valid));
	netif_flush();
	g_fsm.agg_late = g_fsm.rx_released = 0;
	n = ap_build_data(f, g_dev->dev_addr, pl, mk_ip_payload(pl, 308, 5),
			  true, 701, 0, false, false, 0, false, NULL, false);
	g_fsm.held = sta_rx_skb(f, n, AP_FREQ, 0);
	t_deauth_by_us();
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_RX_STOP], 1);
	T_EQ(g_fsm.agg_act[IEEE80211_AMPDU_TX_STOP_FLUSH], 1);
	T_EQ(g_fsm.agg_late, 0);
	T_EQ(g_fsm.rx_released, 1);
	check_rx_ip(300, 5);
	T_ASSERT(!g_fsm.drv_sta);
	T_ASSERT(!agg_sta());
	g_fsm.rx_agg = false;
}

static void t_agg_minstrel(void)
{
	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	agg_connect();
	/* no explicit start: the stack opens it with the data */
	g_apsim.data_rx = 0;
	sta_send_ip(200, 1);
	T_ASSERT(wait_cond(c_agg_oper, 1000));
	agg_send(2, 5);
	T_EQ(g_apsim.data_rx, 3);
	T_ASSERT(g_fsm.qos_last_ampdu);
	T_EQ(g_apsim.addba_req, 1);
	t_deauth_by_us();
}

/* A device whose firmware runs the sessions (TX_AMPDU_SETUP_IN_HW) may
 * pass the AP's answers up: an ADDBA response and a DELBA of the
 * recipient for a session the stack never started change nothing (no
 * driver call, no DELBA back, the TXQ running; a response without
 * A-MSDU support marks the TID's TXQ as such), and the stack starts no
 * session of its own on such a device. */
static void t_agg_fw_session(void)
{
	struct sta_info *sta;
	struct txq_info *txqi;
	u8 body[9];

	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	__set_bit(IEEE80211_HW_TX_AMPDU_SETUP_IN_HW, g_fsm.hw->flags);
	agg_connect();
	sta = agg_sta();
	T_ASSERT(sta);
	T_EQ(ieee80211_start_tx_ba_session(&sta->sta, 0, 0), -EINVAL);
	agg_send(4, 0x40);
	T_EQ(g_apsim.addba_req, 0);
	txqi = to_txq_info(sta->sta.txq[0]);
	T_ASSERT(!test_bit(IEEE80211_TXQ_NO_AMSDU, &txqi->flags));
	/* the response to the firmware's request, no A-MSDU in A-MPDU */
	body[0] = WLAN_CATEGORY_BACK;
	body[1] = WLAN_ACTION_ADDBA_RESP;
	body[2] = 7;
	put_unaligned_le16(WLAN_STATUS_SUCCESS, body + 3);
	put_unaligned_le16(2 | 0 << 2 | 64 << 6, body + 5);
	ap_send_mgmt(IEEE80211_STYPE_ACTION, g_dev->dev_addr, body, 9);
	run_ms(20);
	T_ASSERT(test_bit(IEEE80211_TXQ_NO_AMSDU, &txqi->flags));
	/* the recipient's DELBA of it */
	body[1] = WLAN_ACTION_DELBA;
	put_unaligned_le16(0 << 11 | 0 << 12, body + 2);
	put_unaligned_le16(WLAN_REASON_QSTA_LEAVE_QBSS, body + 4);
	ap_send_mgmt(IEEE80211_STYPE_ACTION, g_dev->dev_addr, body, 6);
	run_ms(20);
	T_ASSERT(!rcu_access_pointer(sta->ampdu_mlme.tid_tx[0]));
	T_ASSERT(!sta->ampdu_mlme.tid_start_tx[0]);
	for (int a = 0; a < (int)ARRAY_SIZE(g_fsm.agg_act); a++)
		T_EQ(g_fsm.agg_act[a], 0);
	T_EQ(g_apsim.delba_rx, 0);
	T_EQ(agg_txq_stopped(), 0);
	g_fsm.qos_tx = g_fsm.qos_ampdu_tx = 0;
	agg_send(3, 0x50);
	T_ASSERT(g_fsm.qos_tx >= 3);
	T_EQ(g_fsm.qos_ampdu_tx, 0);
	T_ASSERT(c_connected());
	t_deauth_by_us();
	__clear_bit(IEEE80211_HW_TX_AMPDU_SETUP_IN_HW, g_fsm.hw->flags);
}

static void t_agg_fuzz(void)
{
	u8 body[64];

	agg_reset(IEEE80211_AMPDU_TX_START_IMMEDIATE);
	g_apsim.addba_answer = false;
	agg_connect();
	for (int i = 0; i < 20000; i++) {
		int n = 3 + (int)(trand() % 40);

		for (int j = 0; j < n; j++)
			body[j] = (u8)trand();
		body[0] = WLAN_CATEGORY_BACK;
		body[1] = (u8)(trand() % 3); /* REQ, RESP, DELBA */
		if (trand() % 4 == 0 && agg_tid0()) /* a matching token */
			body[2] = agg_tid0()->dialog_token;
		if (trand() % 64 == 0)
			ieee80211_start_tx_ba_session(&agg_sta()->sta,
						      (u16)(trand() % 8), 0);
		if (trand() % 64 == 0)
			ieee80211_stop_tx_ba_session(&agg_sta()->sta,
						     (u16)(trand() % 8));
		ap_send_mgmt(IEEE80211_STYPE_ACTION, g_dev->dev_addr, body, n);
		if (i % 64 == 0)
			run_ms(5);
	}
	run_ms(1500);
	T_ASSERT(c_connected());
	/* every TID's queue runs unless a session is being set up */
	for (int t = 0; t < 8; t++) {
		struct sta_info *sta = agg_sta();
		struct tid_ampdu_tx *tx = rcu_access_pointer(sta->ampdu_mlme.tid_tx[t]);

		if (!tx || test_bit(HT_AGG_STATE_OPERATIONAL, &tx->state))
			T_ASSERT(!test_bit(IEEE80211_TXQ_STOP,
					   &to_txq_info(sta->sta.txq[t])->flags));
	}
	t_deauth_by_us();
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
	T_EQ(wl_init_net80211(), 0);
	skb_queue_head_init(&g_air);
	skb_queue_head_init(&g_netif_rx);
	test_case("skb_expand", t_skb_expand);
	test_case("register", t_register);
	if (want("n80211-core")) {
		test_case("scan", t_scan);
		test_case("scan_passive", t_scan_passive);
		test_case("scan_ies", t_scan_ies);
		test_case("connect_ccmp", t_connect_ccmp);
		test_case("replay_dup", t_replay_dup);
		test_case("defrag", t_defrag);
		test_case("amsdu", t_amsdu);
		test_case("defrag_overflow", t_defrag_overflow);
		test_case("amsdu_inject", t_amsdu_inject);
		test_case("rx_list", t_rx_list);
		test_case("group_rekey", t_group_rekey);
		test_case("station_info", t_station_info);
		test_case("scan_connected", t_scan_connected);
		test_case("deauth_from_ap", t_deauth_from_ap);
		test_case("beacon_rate_gone", t_beacon_rate_gone);
		test_case("gcmp256", t_gcmp);
		test_case("deauth_by_us", t_deauth_by_us);
		test_case("tkip_mic_failure", t_tkip_mic_failure);
		test_case("hw_crypto_restart", t_hw_crypto_restart);
		test_case("wep", t_wep);
		test_case("amsdu_split_linear", t_amsdu_split_linear);
		test_case("tx_nocopy", t_tx_nocopy);
		test_case("tx_sg", t_tx_sg);
		test_case("open_data", t_open_data);
		test_case("rx_radiotap_prefix", t_rx_radiotap_prefix);
		test_case("hw_scan_per_band", t_hw_scan_per_band);
		test_case("beacon_loss", t_beacon_loss);
		test_case("ps_offload", t_ps_offload);
		test_case("arp_filter", t_arp_filter);
		test_case("reg_enforce_sta", t_reg_enforce_sta);
		test_case("idle", t_idle);
		test_case("ext_capa", t_ext_capa);
	}
	if (want("n80211-nl")) {
		/* every frame received in pieces, through every path */
		u64 nl0 = g_netif_nonlinear;

		if (!want("n80211-core")) /* the BSS entry */
			test_case("scan", t_scan);
		g_rx_nl = true;
		test_case("nl_connect_ccmp", t_connect_ccmp);
		test_case("nl_replay_dup", t_replay_dup);
		test_case("nl_defrag", t_defrag);
		test_case("nl_amsdu", t_amsdu);
		test_case("nl_defrag_overflow", t_defrag_overflow);
		test_case("nl_amsdu_inject", t_amsdu_inject);
		test_case("nl_rx_list", t_rx_list);
		test_case("nl_group_rekey", t_group_rekey);
		test_case("nl_deauth_from_ap", t_deauth_from_ap);
		test_case("nl_gcmp256", t_gcmp);
		test_case("nl_deauth_by_us", t_deauth_by_us);
		test_case("nl_tkip_mic_failure", t_tkip_mic_failure);
		test_case("nl_hw_crypto_restart", t_hw_crypto_restart);
		test_case("nl_wep", t_wep);
		test_case("nl_amsdu_zero_copy", t_amsdu_zero_copy);
		test_case("nl_open_data", t_open_data);
		test_case("nl_fuzz_rx", t_fuzz_rx);
		g_rx_nl = false;
		kprintf("  %llu frames received in pieces, %llu reached the "
			"core in pieces\n", (unsigned long long)g_rx_nl_frames,
			(unsigned long long)(g_netif_nonlinear - nl0));
		T_ASSERT(g_rx_nl_frames > 1000);
		T_ASSERT(g_netif_nonlinear - nl0 > 20);
	}
	if (want("n80211-rc"))
		test_case("rate_control", t_rate_control);
	if (want("n80211-agg")) {
		if (!want("n80211-core")) /* the BSS entry */
			test_case("scan", t_scan);
		test_case("agg_accept", t_agg_accept);
		test_case("agg_delay", t_agg_delay);
		test_case("agg_refused", t_agg_refused);
		test_case("agg_no_answer", t_agg_no_answer);
		test_case("agg_peer_delba", t_agg_peer_delba);
		test_case("agg_local_stop", t_agg_local_stop);
		test_case("agg_timeout", t_agg_timeout);
		test_case("agg_bar", t_agg_bar);
		test_case("agg_restart", t_agg_restart);
		test_case("agg_sta_gone", t_agg_sta_gone);
		test_case("agg_rx_sta_gone", t_agg_rx_sta_gone);
		test_case("agg_minstrel", t_agg_minstrel);
		test_case("agg_fw_session", t_agg_fw_session);
		test_case("agg_fuzz", t_agg_fuzz);
		agg_off();
	}
	if (want("n80211-fuzz")) {
		test_case("fuzz_elems", t_fuzz_elems);
		test_case("fuzz_radiotap", t_fuzz_radiotap);
		test_case("fuzz_rx", t_fuzz_rx);
	}
	if (want("n80211-perf"))
		test_case("perf", t_perf);
	test_summary_and_exit();
	return 0;
}

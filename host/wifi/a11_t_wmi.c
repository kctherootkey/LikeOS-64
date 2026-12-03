/* Host test of ath11k (host/test-wifi.sh ath1x): hostile WMI events, HTC
 * frames and HTT messages into the driver's receive handlers, with the
 * bytes behind each buffer poisoned (a read past the firmware's length is
 * reported by ASan).  The base structure is set up as far as the handlers
 * need it (WMI and HTC attached, no radio registered: per-radio events
 * find no radio and must be refused cleanly).  ath11k/wmi.c is part of this
 * unit for its static receive function.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath11k/wmi.c"
#include "kernel/dev/nic/wireless/ath/ath11k/dp_rx.h"
#include "kernel/dev/nic/wireless/ath/ath11k/dp_tx.h"
#include "kernel/dev/nic/wireless/ath/ath11k/hif.h"
#include "ath1x_test.h"

/* the events the receive switch handles, the tags it has policies for */
static const u32 a11_events[] = {
	WMI_11D_NEW_COUNTRY_EVENTID,
	WMI_CHAN_INFO_EVENTID,
	WMI_DIAG_EVENTID,
	WMI_GTK_OFFLOAD_STATUS_EVENTID,
	WMI_HOST_FILS_DISCOVERY_EVENTID,
	WMI_MGMT_RX_EVENTID,
	WMI_MGMT_TX_COMPLETION_EVENTID,
	WMI_OBSS_COLOR_COLLISION_DETECTION_EVENTID,
	WMI_OFFLOAD_BCN_TX_STATUS_EVENTID,
	WMI_OFFLOAD_PROB_RESP_TX_STATUS_EVENTID,
	WMI_P2P_NOA_EVENTID,
	WMI_PDEV_BSS_CHAN_INFO_EVENTID,
	WMI_PDEV_CSA_SWITCH_COUNT_STATUS_EVENTID,
	WMI_PDEV_CTL_FAILSAFE_CHECK_EVENTID,
	WMI_PDEV_DFS_RADAR_DETECTION_EVENTID,
	WMI_PDEV_DMA_RING_BUF_RELEASE_EVENTID,
	WMI_PDEV_TEMPERATURE_EVENTID,
	WMI_PDEV_UTF_EVENTID,
	WMI_PEER_ASSOC_CONF_EVENTID,
	WMI_PEER_CFR_CAPTURE_EVENTID,
	WMI_PEER_DELETE_RESP_EVENTID,
	WMI_PEER_STA_KICKOUT_EVENTID,
	WMI_PEER_STA_PS_STATECHG_EVENTID,
	WMI_READY_EVENTID,
	WMI_REG_CHAN_LIST_CC_EVENTID,
	WMI_REG_CHAN_LIST_CC_EXT_EVENTID,
	WMI_ROAM_EVENTID,
	WMI_SCAN_EVENTID,
	WMI_SERVICE_AVAILABLE_EVENTID,
	WMI_SERVICE_READY_EVENTID,
	WMI_SERVICE_READY_EXT2_EVENTID,
	WMI_SERVICE_READY_EXT_EVENTID,
	WMI_TWT_ADD_DIALOG_EVENTID,
	WMI_UPDATE_STATS_EVENTID,
	WMI_VDEV_DELETE_RESP_EVENTID,
	WMI_VDEV_INSTALL_KEY_COMPLETE_EVENTID,
	WMI_VDEV_START_RESP_EVENTID,
	WMI_VDEV_STOPPED_EVENTID,
	WMI_WOW_WAKEUP_HOST_EVENTID,
};
static const u16 a11_tags[] = {
	WMI_TAG_11D_NEW_COUNTRY_EVENT,
	WMI_TAG_ARRAY_BYTE,
	WMI_TAG_ARRAY_UINT32,
	WMI_TAG_CHAN_INFO_EVENT,
	WMI_TAG_GTK_OFFLOAD_STATUS_EVENT,
	WMI_TAG_HOST_SWFDA_EVENT,
	WMI_TAG_MGMT_RX_HDR,
	WMI_TAG_MGMT_TX_COMPL_EVENT,
	WMI_TAG_OBSS_COLOR_COLLISION_EVT,
	WMI_TAG_OFFLOAD_BCN_TX_STATUS_EVENT,
	WMI_TAG_OFFLOAD_PRB_RSP_TX_STATUS_EVENT,
	WMI_TAG_P2P_NOA_EVENT,
	WMI_TAG_P2P_NOA_INFO,
	WMI_TAG_PDEV_BSS_CHAN_INFO_EVENT,
	WMI_TAG_PDEV_CSA_SWITCH_COUNT_STATUS_EVENT,
	WMI_TAG_PDEV_CTL_FAILSAFE_CHECK_EVENT,
	WMI_TAG_PDEV_DFS_RADAR_DETECTION_EVENT,
	WMI_TAG_PDEV_TEMPERATURE_EVENT,
	WMI_TAG_PEER_ASSOC_CONF_EVENT,
	WMI_TAG_PEER_DELETE_RESP_EVENT,
	WMI_TAG_PEER_STA_KICKOUT_EVENT,
	WMI_TAG_PEER_STA_PS_STATECHANGE_EVENT,
	WMI_TAG_PER_CHAIN_RSSI_STATS,
	WMI_TAG_READY_EVENT,
	WMI_TAG_REG_CHAN_LIST_CC_EVENT,
	WMI_TAG_REG_CHAN_LIST_CC_EXT_EVENT,
	WMI_TAG_ROAM_EVENT,
	WMI_TAG_SCAN_EVENT,
	WMI_TAG_SERVICE_AVAILABLE_EVENT,
	WMI_TAG_SERVICE_READY_EVENT,
	WMI_TAG_SERVICE_READY_EXT_EVENT,
	WMI_TAG_SOC_HAL_REG_CAPABILITIES,
	WMI_TAG_SOC_MAC_PHY_HW_MODE_CAPS,
	WMI_TAG_STATS_EVENT,
	WMI_TAG_TWT_ADD_DIALOG_COMPLETE_EVENT,
	WMI_TAG_VDEV_DELETE_RESP_EVENT,
	WMI_TAG_VDEV_INSTALL_KEY_COMPLETE_EVENT,
	WMI_TAG_VDEV_START_RESPONSE_EVENT,
	WMI_TAG_VDEV_STOPPED_EVENT,
};

static struct ath11k_base *g_ab;

/* the host interface: every service on pipe 0 (nothing is sent) */
static int a1x_map_service(struct ath11k_base *ab, u16 service_id,
			   u8 *ul_pipe, u8 *dl_pipe)
{
	*ul_pipe = 0;
	*dl_pipe = 0;
	return 0;
}

static const struct ath11k_hif_ops a1x_hif_ops = {
	.map_service_to_pipe = a1x_map_service,
};
static int g_kinds[3];

/* One buffer into a handler, the bytes behind it poisoned; the handler
 * consumes the buffer, our own hold keeps it from reuse meanwhile. */
static void a11_rx(int kind, const u8 *data, u32 len)
{
	struct sk_buff *skb = dev_alloc_skb(len + 8);
	u8 *tail;
	unsigned int room;

	T_ASSERT(skb);
	skb_put_data(skb, data, len);
	tail = skb_tail_pointer(skb);
	room = skb_tailroom(skb);
	atht_poison(tail, room);
	skb_get(skb);
	local_bh_disable();
	switch (kind) {
	case 0:
		ath11k_wmi_tlv_op_rx(g_ab, skb);
		break;
	case 1:
		ath11k_htc_rx_completion_handler(g_ab, skb);
		break;
	default:
		ath11k_dp_htt_htc_t2h_msg_handler(g_ab, skb);
		break;
	}
	local_bh_enable();
	atht_unpoison(tail, room);
	kfree_skb(skb);
	g_kinds[kind]++;
}

static u32 a11_wmi_event(u8 *b, u32 cap)
{
	u32 len = 4;
	int ntlv = atht_rand() % 6;

	put_unaligned_le32(a11_events[atht_rand() % ARRAY_SIZE(a11_events)] &
			   WMI_CMD_HDR_CMD_ID, b);
	for (int i = 0; i < ntlv && len + 4 < cap; i++) {
		u32 tl = atht_rand() % 4 ? atht_rand() % 128 :
			 atht_rand() % 1024;
		u16 tag = atht_rand() % 8 ? a11_tags[atht_rand() %
					     ARRAY_SIZE(a11_tags)] :
			  (u16)atht_rand();

		if (len + 4 + tl > cap)
			tl = cap - len - 4;
		put_unaligned_le32(FIELD_PREP(WMI_TLV_TAG, tag) |
				   FIELD_PREP(WMI_TLV_LEN, tl), b + len);
		len += 4;
		atht_fill(b + len, tl);
		/* small counts and ids in half of the cases */
		if (atht_rand() % 2)
			for (u32 o = 0; o + 4 <= tl; o += 4)
				put_unaligned_le32(atht_rand() % 8, b + len + o);
		len += tl;
	}
	/* a lying TLV length */
	if (atht_rand() % 4 == 0 && len >= 8)
		put_unaligned_le16((u16)atht_rand(), b + 4 + (atht_rand() %
				   ((len - 4) / 4 ? (len - 4) / 4 : 1)) * 4);
	if (atht_rand() % 8 == 0)
		len = atht_rand() % (len + 1);
	return len;
}

/* A regulatory channel-list event (plain or extended) with rule counts
 * that do not match the rule array behind it (the array is short, empty
 * or missing): the rules must be read only inside the event. */
static u32 a11_reg_event(u8 *b, u32 cap)
{
	bool ext = 0 || atht_rand() % 2;
	u32 hl = ext ? sizeof(struct wmi_reg_chan_list_cc_ext_event) :
		 sizeof(struct wmi_reg_chan_list_cc_event);
	u32 len = 4, nrules = atht_rand() % 4, rl;

	put_unaligned_le32((ext ? WMI_REG_CHAN_LIST_CC_EXT_EVENTID :
			    WMI_REG_CHAN_LIST_CC_EVENTID) & WMI_CMD_HDR_CMD_ID, b);
	put_unaligned_le32(FIELD_PREP(WMI_TLV_TAG, ext ?
				      WMI_TAG_REG_CHAN_LIST_CC_EXT_EVENT :
				      WMI_TAG_REG_CHAN_LIST_CC_EVENT) |
			   FIELD_PREP(WMI_TLV_LEN, hl), b + len);
	len += 4;
	/* every field a small number: counts up to 40 */
	for (u32 o = 0; o + 4 <= hl; o += 4)
		put_unaligned_le32(atht_rand() % 41, b + len + o);
	len += hl;
	rl = nrules * (atht_rand() % 2 ? 12 : 20);
	if (len + 4 + rl > cap)
		rl = 0;
	if (atht_rand() % 4) {
		put_unaligned_le32(FIELD_PREP(WMI_TLV_TAG, WMI_TAG_ARRAY_STRUCT) |
				   FIELD_PREP(WMI_TLV_LEN, rl), b + len);
		len += 4;
		atht_fill(b + len, rl);
		len += rl;
	}
	return len;
}

void a11t_msgfuzz(void)
{
	static struct device *dev;
	int iters = atht_iters(100000);
	struct ath11k_base *ab;
	u8 *b = kmalloc(4096, GFP_KERNEL);

	T_ASSERT(b);
	if (!dev)
		dev = a1xt_device("0000:05:00.0");
	ab = ath11k_core_alloc(dev, 0, ATH11K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_params = *(const struct ath11k_hw_params *)
		a11t_hw_params(ATH11K_HW_WCN6855_HW20);
	ab->hw_rev = ATH11K_HW_WCN6855_HW20;
	ab->hif.ops = &a1x_hif_ops;
	T_EQ(ath11k_wmi_attach(ab), 0);
	T_EQ(ath11k_htc_init(ab), 0);
	init_completion(&ab->dp.htt_tgt_version_received);
	/* endpoint 1: WMI, 2: HTT (as the service connections set them) */
	ab->htc.endpoint[1].service_id = ATH11K_HTC_SVC_ID_WMI_CONTROL;
	ab->htc.endpoint[1].ep_ops.ep_rx_complete = ath11k_wmi_tlv_op_rx;
	ab->htc.endpoint[2].service_id = ATH11K_HTC_SVC_ID_HTT_DATA_MSG;
	ab->htc.endpoint[2].ep_ops.ep_rx_complete =
		ath11k_dp_htt_htc_t2h_msg_handler;
	g_ab = ab;
	memset(g_kinds, 0, sizeof(g_kinds));
	for (int i = 0; i < iters; i++) {
		u32 len;

		/* WMI events straight into the receive function */
		len = a11_wmi_event(b, 4096);
		a11_rx(0, b, len);
		/* every 8th: a regulatory event with lying rule counts */
		if (i % 8 == 0) {
			len = a11_reg_event(b, 4096);
			a11_rx(0, b, len);
		}

		/* HTC frames: header + payload, sometimes with a trailer of
		 * credit/lookahead records, to the control, WMI or HTT
		 * endpoint or a bad one */
		len = atht_rand() % 4 ? 8 + atht_rand() % 120 :
		      atht_rand() % 600;
		atht_fill(b, len);
		if (len >= 8) {
			u32 info = (u32)atht_rand();
			u32 pl = len - 8;

			if (atht_rand() % 4)
				info = (info & ~GENMASK(23, 8)) | (pl << 8);
			if (atht_rand() % 2)
				info = (info & ~GENMASK(7, 0)) |
				       (u32)(atht_rand() % 4);
			put_unaligned_le32(info, b);
		}
		a11_rx(1, b, len);

		/* HTT target-to-host messages */
		len = atht_rand() % 4 ? atht_rand() % 64 : atht_rand() % 1024;
		atht_fill(b, len);
		if (len)
			b[0] = (u8)(atht_rand() % 0x30);
		for (u32 o = 4; o + 4 <= len && atht_rand() % 2; o += 4)
			put_unaligned_le32(atht_rand() % 16, b + o);
		a11_rx(2, b, len);
	}
	kprintf("ath11k: %d WMI events, %d HTC frames, %d HTT messages\n",
	       g_kinds[0], g_kinds[1], g_kinds[2]);
	g_ab = NULL;
	ath11k_wmi_detach(ab);
	ath11k_core_free(ab);
	kfree(b);
}

/* ===========================================================================
 * connect11: a registered WCN6855 radio and a connection end to end
 * (conn_sim.c) with the firmware's validation
 *
 * The radio is built as the firmware-ready path leaves it (core start
 * after QMI: the capabilities the service-ready events report, the
 * regulatory domain of the channel-list event, the data path), then
 * registered with net80211 by the driver's own ath11k_mac_register.  The
 * driver's HTC sends are taken at link time (--wrap=ath11k_htc_send): a
 * WMI command goes to the firmware model below, which checks it and
 * answers what the driver waits for (vdev start response, vdev stopped,
 * peer map/unmap, peer association confirmation, key installation
 * complete, peer and vdev delete responses, the management frame
 * completion, scan events) from its own worker, as the target does.
 * ======================================================================== */

#include "conn_sim.h"

int __real_ath11k_htc_send(struct ath11k_htc *htc, enum ath11k_htc_ep_id eid,
			   struct sk_buff *skb);
int __wrap_ath11k_htc_send(struct ath11k_htc *htc, enum ath11k_htc_ep_id eid,
			   struct sk_buff *skb);

/* What the firmware requires: a vdev started once created (its beacon
 * interval and DTIM period never 0 for a client once the link has its
 * BSS), up only when started, with an AID, the BSSID and an associated
 * peer of that BSSID, and valid WMM parameters (CW 2^n-1, CWmin <= CWmax,
 * AIFS 1..15) by then; a peer on a created vdev, associated with an AID,
 * legacy rates and a listen interval; keys only for a known peer of a vdev
 * that is up. */
enum { E_VCREATE = 1, E_VSTART, E_VUP, E_VDOWN, E_VSTOP, E_VDELETE,
       E_PCREATE, E_PASSOC, E_PDELETE, E_KEY, E_WMM, E_SCAN };

#define EFW_VDEVS 16
#define EFW_PEERS 32

static struct {
	bool on;
	int errors;
	struct ath11k_base *ab;
	spinlock_t lock;
	struct sk_buff_head events; /* WMI events to deliver */
	struct work_struct work;
	struct workqueue_struct *wq;
	struct {
		bool created, started, up, wmm_set;
		u32 type;
		struct wmi_wmm_params wmm[4];
	} vdev[EFW_VDEVS];
	struct {
		bool used, assoc;
		u32 vdev;
		u8 addr[ETH_ALEN];
	} peer[EFW_PEERS];
	u32 scan_id, scan_vdev;
	bool scanning;
	u32 tcl_tail[DP_TCL_NUM_RING_MAX]; /* the TX engine's read position */
	int tx_done;
	struct {
		u8 kind;
		u32 a;
	} log[1024];
	int n;
} g_efw;

static void efw_err(const char *fmt, ...) __printf(1, 2);
static void efw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_efw.errors++;
}

static void efw_log(u8 kind, u32 a)
{
	if (g_efw.n < (int)ARRAY_SIZE(g_efw.log)) {
		g_efw.log[g_efw.n].kind = kind;
		g_efw.log[g_efw.n].a = a;
		g_efw.n++;
	}
}

static const char *efw_name(u8 k)
{
	static const char *const n[] = { "?", "VDEV_CREATE", "VDEV_START",
		"VDEV_UP", "VDEV_DOWN", "VDEV_STOP", "VDEV_DELETE",
		"PEER_CREATE", "PEER_ASSOC", "PEER_DELETE", "INSTALL_KEY",
		"WMM_PARAMS", "START_SCAN" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void efw_dump(int from)
{
	for (int i = from; i < g_efw.n; i++)
		kprintf("    %3d %-14s %u\n", i, efw_name(g_efw.log[i].kind),
			g_efw.log[i].a);
}

/* An event of one TLV, delivered from the worker. */
static void efw_event(u32 id, u16 tag, const void *body, u32 len)
{
	struct sk_buff *skb = dev_alloc_skb(len + 16);
	u32 h;

	T_ASSERT(skb);
	h = FIELD_PREP(WMI_CMD_HDR_CMD_ID, id);
	skb_put_data(skb, &h, 4);
	h = FIELD_PREP(WMI_TLV_TAG, tag) | FIELD_PREP(WMI_TLV_LEN, len);
	skb_put_data(skb, &h, 4);
	skb_put_data(skb, body, len);
	*(u32 *)skb->cb = 0;
	skb_queue_tail(&g_efw.events, skb);
	queue_work(g_efw.wq, &g_efw.work);
}

/* HTT: the peer map/unmap of the target (straight into the driver's
 * handlers, from the worker too) */
struct efw_htt {
	bool map;
	u8 vdev;
	u16 peer_id;
	u8 addr[ETH_ALEN];
};

static void efw_htt(bool map, u8 vdev, u16 peer_id, const u8 *addr)
{
	struct sk_buff *skb = dev_alloc_skb(sizeof(struct efw_htt) + 16);
	struct efw_htt *m;

	T_ASSERT(skb);
	m = skb_put_zero(skb, sizeof(*m));
	m->map = map;
	m->vdev = vdev;
	m->peer_id = peer_id;
	if (addr)
		memcpy(m->addr, addr, ETH_ALEN);
	*(u32 *)skb->cb = 1;
	skb_queue_tail(&g_efw.events, skb);
	queue_work(g_efw.wq, &g_efw.work);
}

static void efw_work(struct work_struct *work)
{
	struct sk_buff *skb;

	(void)work;
	while ((skb = skb_dequeue(&g_efw.events))) {
		if (*(u32 *)skb->cb == 1) {
			struct efw_htt *m = (void *)skb->data;

			if (m->map)
				ath11k_peer_map_event(g_efw.ab, m->vdev, m->peer_id,
						      m->addr, 0, m->peer_id);
			else
				ath11k_peer_unmap_event(g_efw.ab, m->peer_id);
			dev_kfree_skb(skb);
			continue;
		}
		local_bh_disable();
		ath11k_wmi_tlv_op_rx(g_efw.ab, skb);
		local_bh_enable();
	}
}

static int efw_peer(u32 vdev, const u8 *addr)
{
	for (int i = 0; i < EFW_PEERS; i++)
		if (g_efw.peer[i].used && g_efw.peer[i].vdev == vdev &&
		    ether_addr_equal(g_efw.peer[i].addr, addr))
			return i;
	return -1;
}

static bool efw_wmm_ok(const struct wmi_wmm_params *w)
{
	return w->cwmin && w->cwmin <= w->cwmax && !(w->cwmin & (w->cwmin + 1)) &&
	       !(w->cwmax & (w->cwmax + 1)) && w->aifs >= 1 && w->aifs <= 15;
}

static void efw_cmd(u32 id, const u8 *b, u32 len)
{
	const u8 *c = b; /* the command's structure, its TLV header first */
	u32 vdev = len >= 8 ? get_unaligned_le32(c + 4) : 0;

	if (vdev >= EFW_VDEVS)
		vdev = 0;
	switch (id) {
	case WMI_VDEV_CREATE_CMDID: {
		const struct wmi_vdev_create_cmd *v = (const void *)c;

		g_efw.vdev[vdev].created = true;
		g_efw.vdev[vdev].type = v->vdev_type;
		efw_log(E_VCREATE, vdev);
		break;
	}
	case WMI_VDEV_DELETE_CMDID: {
		struct wmi_vdev_delete_resp_event ev = { .vdev_id = vdev };

		if (g_efw.vdev[vdev].started)
			efw_err("vdev %u deleted while started", vdev);
		memset(&g_efw.vdev[vdev], 0, sizeof(g_efw.vdev[vdev]));
		efw_log(E_VDELETE, vdev);
		efw_event(WMI_VDEV_DELETE_RESP_EVENTID,
			  WMI_TAG_VDEV_DELETE_RESP_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_START_REQUEST_CMDID:
	case WMI_VDEV_RESTART_REQUEST_CMDID: {
		const struct wmi_vdev_start_request_cmd *v = (const void *)c;
		struct wmi_vdev_start_resp_event ev = {
			.vdev_id = vdev,
			.resp_type = id == WMI_VDEV_START_REQUEST_CMDID ?
				WMI_VDEV_START_RESP_EVENT : WMI_VDEV_RESTART_RESP_EVENT,
			.chain_mask = 3,
			.cfgd_tx_streams = 2,
			.cfgd_rx_streams = 2,
		};

		if (!g_efw.vdev[vdev].created)
			efw_err("start of vdev %u never created", vdev);
		if (id == WMI_VDEV_START_REQUEST_CMDID &&
		    g_efw.vdev[vdev].started)
			efw_err("vdev %u started twice", vdev);
		g_efw.vdev[vdev].started = true;
		efw_log(E_VSTART, v->beacon_interval);
		efw_event(WMI_VDEV_START_RESP_EVENTID,
			  WMI_TAG_VDEV_START_RESPONSE_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_STOP_CMDID: {
		struct wmi_vdev_stopped_event ev = { .vdev_id = vdev };

		if (!g_efw.vdev[vdev].started)
			efw_err("stop of vdev %u not started", vdev);
		/* (a stop of a vdev that is up takes it down: the driver
		 * stops a station vdev at the AP peer's removal on chips
		 * that start it late, before the disassociation's down) */
		g_efw.vdev[vdev].started = false;
		g_efw.vdev[vdev].up = false;
		efw_log(E_VSTOP, vdev);
		efw_event(WMI_VDEV_STOPPED_EVENTID, WMI_TAG_VDEV_STOPPED_EVENT,
			  &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_UP_CMDID: {
		const struct wmi_vdev_up_cmd *u = (const void *)c;
		int pi;

		if (!g_efw.vdev[vdev].started)
			efw_err("vdev %u up while not started", vdev);
		if (g_efw.vdev[vdev].type == WMI_VDEV_TYPE_STA) {
			if (!u->vdev_assoc_id)
				efw_err("station vdev %u up with AID 0", vdev);
			if (is_zero_ether_addr(u->vdev_bssid.addr))
				efw_err("station vdev %u up without BSSID", vdev);
			pi = efw_peer(vdev, u->vdev_bssid.addr);
			if (pi < 0 || !g_efw.peer[pi].assoc)
				efw_err("station vdev %u up without an associated peer of its BSSID",
					vdev);
			if (!g_efw.vdev[vdev].wmm_set)
				efw_err("station vdev %u up without WMM parameters", vdev);
			for (int a = 0; a < 4 && g_efw.vdev[vdev].wmm_set; a++)
				if (!efw_wmm_ok(&g_efw.vdev[vdev].wmm[a]))
					efw_err("station vdev %u up with invalid WMM parameters of AC %d",
						vdev, a);
		}
		g_efw.vdev[vdev].up = true;
		efw_log(E_VUP, u->vdev_assoc_id);
		break;
	}
	case WMI_VDEV_DOWN_CMDID:
		g_efw.vdev[vdev].up = false;
		efw_log(E_VDOWN, vdev);
		break;
	case WMI_VDEV_SET_WMM_PARAMS_CMDID: {
		const struct wmi_vdev_set_wmm_params_cmd *w = (const void *)c;

		if (len < sizeof(*w))
			break;
		if (w->wmm_param_type == WMI_WMM_PARAM_TYPE_11AX_MU_EDCA) {
			/* MU EDCA: exponents of the contention window,
			 * AIFSN 0 (EDCA off under MU) .. 15 */
			for (int a = 0; a < 4; a++) {
				const struct wmi_wmm_params *m = &w->wmm_params[a];

				if (m->cwmin > 15 || m->cwmax > 15 ||
				    m->cwmin > m->cwmax || m->aifs > 15)
					efw_err("MU EDCA of AC %d invalid (ecw %u/%u aifsn %u)",
						a, m->cwmin, m->cwmax, m->aifs);
			}
			efw_log(E_WMM, vdev);
			break;
		}
		if (w->wmm_param_type != WMI_WMM_PARAM_TYPE_LEGACY)
			efw_err("WMM parameters of type %u", w->wmm_param_type);
		for (int a = 0; a < 4; a++)
			g_efw.vdev[vdev].wmm[a] = w->wmm_params[a];
		g_efw.vdev[vdev].wmm_set = true;
		efw_log(E_WMM, vdev);
		break;
	}
	case WMI_PEER_CREATE_CMDID: {
		const struct wmi_peer_create_cmd *p = (const void *)c;
		int i;

		if (!g_efw.vdev[vdev].created)
			efw_err("peer on vdev %u never created", vdev);
		if (efw_peer(vdev, p->peer_macaddr.addr) >= 0)
			efw_err("peer %pM created twice", p->peer_macaddr.addr);
		for (i = 0; i < EFW_PEERS && g_efw.peer[i].used; i++)
			;
		T_ASSERT(i < EFW_PEERS);
		g_efw.peer[i].used = true;
		g_efw.peer[i].assoc = false;
		g_efw.peer[i].vdev = vdev;
		memcpy(g_efw.peer[i].addr, p->peer_macaddr.addr, ETH_ALEN);
		efw_log(E_PCREATE, (u32)i);
		efw_htt(true, (u8)vdev, (u16)(i + 1), p->peer_macaddr.addr);
		break;
	}
	case WMI_PEER_DELETE_CMDID: {
		const struct wmi_peer_delete_cmd *p = (const void *)c;
		struct wmi_peer_delete_resp_event ev = { .vdev_id = vdev };
		int i = efw_peer(vdev, p->peer_macaddr.addr);

		if (i < 0) {
			efw_err("delete of unknown peer %pM", p->peer_macaddr.addr);
			break;
		}
		g_efw.peer[i].used = false;
		efw_log(E_PDELETE, (u32)i);
		ev.peer_macaddr = p->peer_macaddr;
		efw_htt(false, (u8)vdev, (u16)(i + 1), NULL);
		efw_event(WMI_PEER_DELETE_RESP_EVENTID,
			  WMI_TAG_PEER_DELETE_RESP_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_PEER_ASSOC_CMDID: {
		const struct wmi_peer_assoc_complete_cmd *p = (const void *)c;
		struct wmi_peer_assoc_conf_event ev = {};
		int i;

		if (len < sizeof(*p))
			break;
		i = efw_peer(p->vdev_id, p->peer_macaddr.addr);
		if (i < 0)
			efw_err("association of unknown peer %pM", p->peer_macaddr.addr);
		if (!p->peer_associd)
			efw_err("peer %pM associated with AID 0", p->peer_macaddr.addr);
		if (!p->num_peer_legacy_rates)
			efw_err("peer %pM associated without legacy rates",
				p->peer_macaddr.addr);
		if (!p->peer_listen_intval)
			efw_err("peer %pM associated with listen interval 0",
				p->peer_macaddr.addr);
		if (i >= 0)
			g_efw.peer[i].assoc = true;
		efw_log(E_PASSOC, p->peer_associd);
		ev.vdev_id = p->vdev_id;
		ev.peer_macaddr = p->peer_macaddr;
		efw_event(WMI_PEER_ASSOC_CONF_EVENTID,
			  WMI_TAG_PEER_ASSOC_CONF_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_INSTALL_KEY_CMDID: {
		const struct wmi_vdev_install_key_cmd *k = (const void *)c;
		struct wmi_vdev_install_key_compl_event ev = {};
		int i;

		if (len < offsetof(struct wmi_vdev_install_key_cmd, key_txmic_len))
			break;
		/* (a removal: cipher none, no key data) */
		bool del = k->key_cipher == WMI_CIPHER_NONE;

		i = efw_peer(vdev, k->peer_macaddr.addr);
		if (i < 0)
			efw_err("key %u for unknown peer %pM", k->key_idx,
				k->peer_macaddr.addr);
		if (!del && !g_efw.vdev[vdev].up)
			efw_err("key %u on vdev %u not up", k->key_idx, vdev);
		if (!del && (k->key_cipher != WMI_CIPHER_AES_CCM ||
			     k->key_len != 16 ||
			     len < sizeof(*k) + 4 + k->key_len))
			efw_err("key %u: cipher %u length %u in %u bytes",
				k->key_idx, k->key_cipher, k->key_len, len);
		efw_log(E_KEY, del ? 0 : k->key_len);
		ev.vdev_id = vdev;
		ev.peer_macaddr = k->peer_macaddr;
		ev.key_idx = k->key_idx;
		ev.key_flags = k->key_flags;
		ev.status = WMI_VDEV_INSTALL_KEY_COMPL_STATUS_SUCCESS;
		efw_event(WMI_VDEV_INSTALL_KEY_COMPLETE_EVENTID,
			  WMI_TAG_VDEV_INSTALL_KEY_COMPLETE_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_START_SCAN_CMDID: {
		const struct wmi_start_scan_cmd *s = (const void *)c;
		struct wmi_scan_event ev = {
			.event_type = WMI_SCAN_EVENT_STARTED,
			.reason = WMI_SCAN_REASON_COMPLETED,
			.scan_id = s->scan_id,
			.vdev_id = s->vdev_id,
		};

		g_efw.scan_id = s->scan_id;
		g_efw.scan_vdev = s->vdev_id;
		g_efw.scanning = true;
		efw_log(E_SCAN, s->vdev_id);
		efw_event(WMI_SCAN_EVENTID, WMI_TAG_SCAN_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_STOP_SCAN_CMDID: {
		struct wmi_scan_event ev = {
			.event_type = WMI_SCAN_EVENT_COMPLETED,
			.reason = WMI_SCAN_REASON_CANCELLED,
			.scan_id = g_efw.scan_id,
			.vdev_id = g_efw.scan_vdev,
		};

		if (g_efw.scanning)
			efw_event(WMI_SCAN_EVENTID, WMI_TAG_SCAN_EVENT, &ev,
				  sizeof(ev));
		g_efw.scanning = false;
		break;
	}
	case WMI_MGMT_TX_SEND_CMDID: {
		const struct wmi_mgmt_send_cmd *m = (const void *)c;
		struct wmi_mgmt_tx_compl_event ev = {
			.desc_id = m->desc_id,
			.status = 0,
		};

		efw_event(WMI_MGMT_TX_COMPLETION_EVENTID,
			  WMI_TAG_MGMT_TX_COMPL_EVENT, &ev, sizeof(ev));
		break;
	}
	default:
		break;
	}
}

int __wrap_ath11k_htc_send(struct ath11k_htc *htc, enum ath11k_htc_ep_id eid,
			   struct sk_buff *skb)
{
	struct ath11k_base *ab = htc->ab;

	if (!g_efw.ab || ab != g_efw.ab)
		return __real_ath11k_htc_send(htc, eid, skb);
	if (eid == ab->wmi_ab.wmi[0].eid && skb->len >= 4) {
		u32 id = FIELD_GET(WMI_CMD_HDR_CMD_ID,
				   get_unaligned_le32(skb->data));

		spin_lock_bh(&g_efw.lock);
		efw_cmd(id, skb->data + 4, skb->len - 4);
		spin_unlock_bh(&g_efw.lock);
	}
	/* (HTT messages to the target: taken) */
	dev_kfree_skb_any(skb);
	return 0;
}

static int efw_errors(void *ctx)
{
	(void)ctx;
	return g_efw.errors;
}

/* The transmit engine: what the driver queued on the TCL data rings
 * (a buffer address in reach of the device and a length) goes out and is
 * acknowledged; its release descriptor goes on the ring's completion
 * (WBM) ring, and the completion handler runs as the interrupt's NAPI
 * would. */
static void efw_tx_engine(void)
{
	struct ath11k_base *ab = g_efw.ab;
	struct ath11k_dp *dp = &ab->dp;

	for (int r = 0; r < (int)ab->hw_params.hal_params->num_tx_rings; r++) {
		struct hal_srng *tcl =
			&ab->hal.srng_list[dp->tx_ring[r].tcl_data_ring.ring_id];
		struct hal_srng *wbm =
			&ab->hal.srng_list[dp->tx_ring[r].tcl_comp_ring.ring_id];
		bool any = false;

		spin_lock_bh(&tcl->lock);
		while (g_efw.tcl_tail[r] != tcl->u.src_ring.hp) {
			const struct hal_tcl_data_cmd *c = (const void *)
				(tcl->ring_base_vaddr + g_efw.tcl_tail[r] +
				 sizeof(struct hal_tlv_hdr) / 4);
			struct hal_wbm_release_ring *w;
			u64 pa = FIELD_GET(BUFFER_ADDR_INFO0_ADDR,
					   c->buf_addr_info.info0) |
				 ((u64)FIELD_GET(BUFFER_ADDR_INFO1_ADDR,
						 c->buf_addr_info.info1)
				  << HAL_ADDR_MSB_REG_SHIFT);
			u32 len = FIELD_GET(HAL_TCL_DATA_CMD_INFO1_DATA_LEN,
					    c->info1);
			u32 hp = READ_ONCE(*wbm->u.dst_ring.hp_addr);

			if (!pa || pa + len > DMA_BIT_MASK(36) || !len)
				efw_err("TCL descriptor: buffer 0x%llx length %u",
					(unsigned long long)pa, len);
			w = (void *)(wbm->ring_base_vaddr + hp);
			memset(w, 0, sizeof(*w));
			w->buf_addr_info = c->buf_addr_info;
			w->info0 = FIELD_PREP(HAL_WBM_RELEASE_INFO0_REL_SRC_MODULE,
					      HAL_WBM_REL_SRC_MODULE_TQM) |
				   FIELD_PREP(HAL_WBM_RELEASE_INFO0_TQM_RELEASE_REASON,
					      HAL_WBM_TQM_REL_REASON_FRAME_ACKED);
			w->info1 = FIELD_PREP(HAL_WBM_RELEASE_INFO1_TRANSMIT_COUNT, 1);
			WRITE_ONCE(*wbm->u.dst_ring.hp_addr,
				   (hp + wbm->entry_size) % wbm->ring_size);
			g_efw.tcl_tail[r] = (g_efw.tcl_tail[r] + tcl->entry_size) %
					    tcl->ring_size;
			WRITE_ONCE(*tcl->u.src_ring.tp_addr, g_efw.tcl_tail[r]);
			g_efw.tx_done++;
			any = true;
		}
		spin_unlock_bh(&tcl->lock);
		if (any) {
			local_bh_disable();
			ath11k_dp_tx_completion_handler(ab, r);
			local_bh_enable();
		}
	}
}

static void efw_pump(void *ctx)
{
	(void)ctx;
	flush_workqueue(g_efw.wq);
	efw_tx_engine();
}

static void efw_scan_done(void *ctx)
{
	struct wmi_scan_event ev = {
		.event_type = WMI_SCAN_EVENT_COMPLETED,
		.reason = WMI_SCAN_REASON_COMPLETED,
	};

	(void)ctx;
	spin_lock_bh(&g_efw.lock);
	ev.scan_id = g_efw.scan_id;
	ev.vdev_id = g_efw.scan_vdev;
	g_efw.scanning = false;
	efw_event(WMI_SCAN_EVENTID, WMI_TAG_SCAN_EVENT, &ev, sizeof(ev));
	spin_unlock_bh(&g_efw.lock);
}

static void efw_expect(int from, const u8 *k, int n, const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_efw.n; i++)
			if (g_efw.log[i].kind == k[s]) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				efw_name(k[s]));
			efw_dump(from);
			T_ASSERT(found);
		}
	}
}

/* The regulatory domain of the channel-list event: 2.4 GHz 1-13, 5 GHz
 * UNII-1 (80 MHz) and UNII-3 */
static struct ieee80211_regdomain *efw_regd(void)
{
	struct ieee80211_regdomain *r = kzalloc(sizeof(*r) +
						3 * sizeof(r->reg_rules[0]),
						GFP_KERNEL);

	T_ASSERT(r);
	r->n_reg_rules = 3;
	r->alpha2[0] = 'U';
	r->alpha2[1] = 'S';
	r->reg_rules[0] = (struct ieee80211_reg_rule)REG_RULE(2402, 2472, 40, 0, 30, 0);
	r->reg_rules[1] = (struct ieee80211_reg_rule)REG_RULE(5170, 5250, 80, 0, 23, 0);
	r->reg_rules[2] = (struct ieee80211_reg_rule)REG_RULE(5735, 5835, 80, 0, 30, 0);
	return r;
}

static u32 efw_rr(struct ath11k_base *ab, u32 addr)
{
	(void)ab;
	(void)addr;
	return 0;
}

static void efw_wr(struct ath11k_base *ab, u32 addr, u32 v)
{
	(void)ab;
	(void)addr;
	(void)v;
}

static const struct ath11k_hif_ops efw_hif_ops = {
	.read32 = efw_rr,
	.write32 = efw_wr,
	.map_service_to_pipe = a1x_map_service,
};

void a11t_connect(void)
{
	static struct cs_dev d;
	static const u8 mac[ETH_ALEN] = { 0x00, 0x03, 0x7f, 0x11, 0x68, 0x55 };
	/* at the channel assignment the vdev started, the AP's peer, at the
	 * association its WMM parameters, the peer associated, the vdev up,
	 * the keys; the peer deleted, the vdev down and stopped */
	static const u8 conn[] = { E_VSTART, E_PCREATE, E_WMM, E_PASSOC, E_VUP,
				   E_KEY, E_KEY };
	static const u8 disc[] = { E_PDELETE, E_VDOWN, E_VSTOP };
	/* chips that start the vdev late (vdev_start_delay, WCN6855): at the
	 * AP peer's creation, and stop it at the peer's removal */
	static const u8 conn_d[] = { E_PCREATE, E_VSTART, E_WMM, E_PASSOC,
				     E_VUP, E_KEY, E_KEY };
	static const u8 disc_d[] = { E_VSTOP, E_PDELETE, E_VDOWN };
	bool late;
	/* and WPA3-Personal last: SAE, MFP, the integrity group key */
	struct cs_ap *aps[4] = { &cs_ap24, &cs_ap5, &cs_ap24, &cs_ap5 };
	struct device *dev = a1xt_device("0000:06:00.0");
	struct ath11k_pdev_cap *cap;
	struct ath11k_base *ab;
	struct ath11k *ar;
	struct net_device *nd;

	ab = ath11k_core_alloc(dev, 0, ATH11K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_params = *(const struct ath11k_hw_params *)
		a11t_hw_params(ATH11K_HW_WCN6855_HW20);
	ab->hw_rev = ATH11K_HW_WCN6855_HW20;
	ab->hif.ops = &efw_hif_ops;
	memset(&g_efw, 0, sizeof(g_efw));
	spin_lock_init(&g_efw.lock);
	skb_queue_head_init(&g_efw.events);
	INIT_WORK(&g_efw.work, efw_work);
	g_efw.wq = alloc_ordered_workqueue("a11fw", 0);
	T_ASSERT(g_efw.wq);
	g_efw.ab = ab;
	g_efw.on = true;
	/* what core start learned from the service-ready events */
	T_EQ(ath11k_hal_srng_init(ab), 0);
	T_EQ(ath11k_wmi_attach(ab), 0);
	T_EQ(ath11k_htc_init(ab), 0);
	ab->wmi_ab.wmi[0].eid = 1;
	ab->dp.eid = 2;
	ab->num_radios = 1;
	ab->free_vdev_map = (1LL << TARGET_NUM_VDEVS(ab)) - 1;
	ab->target_caps.num_rf_chains = 2;
	ab->hal_reg_cap[0].low_2ghz_chan = 2412;
	ab->hal_reg_cap[0].high_2ghz_chan = 2484;
	ab->hal_reg_cap[0].low_5ghz_chan = 5150;
	ab->hal_reg_cap[0].high_5ghz_chan = 5885;
	ab->pdevs[0].pdev_id = 0;
	memcpy(ab->pdevs[0].mac_addr, mac, ETH_ALEN);
	ab->pdevs_macaddr_valid = true;
	cap = &ab->pdevs[0].cap;
	cap->supported_bands = WMI_HOST_WLAN_2G_CAP | WMI_HOST_WLAN_5G_CAP;
	cap->tx_chain_mask = 3;
	cap->rx_chain_mask = 3;
	cap->vht_cap = IEEE80211_VHT_CAP_MAX_MPDU_LENGTH_11454 |
		       IEEE80211_VHT_CAP_SHORT_GI_80 | IEEE80211_VHT_CAP_RXLDPC;
	cap->vht_mcs = 0xfffa;
	cap->he_mcs = 0xfffa;
	for (int b = 0; b < 2; b++) {
		cap->band[b].ht_cap_info = WMI_HT_CAP_ENABLED |
					   WMI_HT_CAP_HT20_SGI |
					   WMI_HT_CAP_HT40_SGI;
		cap->band[b].he_mcs = 0xfffa;
	}
	ab->default_regd[0] = efw_regd();
	T_EQ(ath11k_dp_alloc(ab), 0);
	T_EQ(ath11k_mac_allocate(ab), 0);
	ath11k_dp_pdev_pre_alloc(ab);
	T_EQ(ath11k_dp_pdev_alloc(ab), 0);
	T_EQ(ath11k_mac_register(ab), 0);
	ar = ab->pdevs[0].ar;
	T_ASSERT(ar);
	nd = atht_first_netdev(ar->hw);
	T_ASSERT(nd);
	memset(&d, 0, sizeof(d));
	d.name = "ath11k (WCN6855)";
	d.hw = ar->hw;
	d.ndev = nd;
	d.pump = efw_pump;
	d.scan_done = efw_scan_done;
	d.fw_errors = efw_errors;
	d.netif_count = atht_netif_count;
	cs_attach(&d);
	T_ASSERT(cs_can_sae());
	for (int a = 0; a < 4; a++) {
		int from = g_efw.n, mid = from, keys = 0;

		if (a == 3)
			cs_connection_sae(aps[a]);
		else
			cs_connection(aps[a]);
		kprintf("  ath11k: firmware commands:\n");
		efw_dump(from);
		late = ab->hw_params.vdev_start_delay;
		efw_expect(from, late ? conn_d : conn, ARRAY_SIZE(conn),
			   "connection");
		for (int i = g_efw.n - 1; i >= from; i--)
			if (g_efw.log[i].kind == E_KEY && g_efw.log[i].a) {
				mid = i;
				break;
			}
		efw_expect(mid, late ? disc_d : disc, ARRAY_SIZE(disc),
			   "disconnection");
		/* pairwise and group key (the integrity group key of SAE
		 * stays in software: the driver does BIP on the host) */
		for (int i = from; i < mid + 1; i++)
			keys += g_efw.log[i].kind == E_KEY && g_efw.log[i].a;
		T_EQ(keys, 2);
		T_EQ(g_efw.errors, 0);
	}
	/* the data frames went through the transmit rings, acknowledged */
	kprintf("  ath11k: %d frames through the TCL rings\n", g_efw.tx_done);
	T_ASSERT(g_efw.tx_done > 0);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, 0), 0);
	rtnl_unlock();
	cs_detach();
	flush_workqueue(g_efw.wq);
	g_efw.on = false;
	/* (the radio stays registered: the process ends with the test) */
}

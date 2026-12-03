/* Host test of ath12k (host/test-wifi.sh ath1x): hostile WMI events, HTC
 * frames and HTT messages into the driver's receive handlers, with the
 * bytes behind each buffer poisoned (a read past the firmware's length is
 * reported by ASan).  The base structure is set up as far as the handlers
 * need it (WMI and HTC attached, no radio registered: per-radio events
 * find no radio and must be refused cleanly).  ath12k/wmi.c is part of this
 * unit for its static receive function.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath12k/wmi.c"
#include "kernel/dev/nic/wireless/ath/ath12k/hif.h"
#include "ath1x_test.h"
int ath12k_wifi7_arch_init(struct ath12k_base *ab);
void ath12k_wifi7_arch_deinit(struct ath12k_base *ab);

/* the events the receive switch handles, the tags it has policies for */
static const u32 a12_events[] = {
	WMI_11D_NEW_COUNTRY_EVENTID,
	WMI_CHAN_INFO_EVENTID,
	WMI_DCS_INTERFERENCE_EVENTID,
	WMI_DIAG_EVENTID,
	WMI_GTK_OFFLOAD_STATUS_EVENTID,
	WMI_HALPHY_STATS_CTRL_PATH_EVENTID,
	WMI_HOST_FILS_DISCOVERY_EVENTID,
	WMI_MGMT_RX_EVENTID,
	WMI_MGMT_RX_FW_CONSUMED_EVENTID,
	WMI_MGMT_TX_COMPLETION_EVENTID,
	WMI_MLO_SETUP_COMPLETE_EVENTID,
	WMI_MLO_TEARDOWN_COMPLETE_EVENTID,
	WMI_OBSS_COLOR_COLLISION_DETECTION_EVENTID,
	WMI_OFFLOAD_BCN_TX_STATUS_EVENTID,
	WMI_OFFLOAD_PROB_RESP_TX_STATUS_EVENTID,
	WMI_P2P_NOA_EVENTID,
	WMI_PDEV_BSS_CHAN_INFO_EVENTID,
	WMI_PDEV_CSA_SWITCH_COUNT_STATUS_EVENTID,
	WMI_PDEV_CTL_FAILSAFE_CHECK_EVENTID,
	WMI_PDEV_DFS_RADAR_DETECTION_EVENTID,
	WMI_PDEV_DMA_RING_BUF_RELEASE_EVENTID,
	WMI_PDEV_DMA_RING_CFG_RSP_EVENTID,
	WMI_PDEV_GET_HALPHY_CAL_STATUS_EVENTID,
	WMI_PDEV_RSSI_DBM_CONVERSION_PARAMS_INFO_EVENTID,
	WMI_PDEV_TEMPERATURE_EVENTID,
	WMI_PDEV_UTF_EVENTID,
	WMI_PEER_ASSOC_CONF_EVENTID,
	WMI_PEER_DELETE_RESP_EVENTID,
	WMI_PEER_OPER_MODE_CHANGE_EVENTID,
	WMI_PEER_STA_KICKOUT_EVENTID,
	WMI_READY_EVENTID,
	WMI_REG_CHAN_LIST_CC_EXT_EVENTID,
	WMI_RFKILL_STATE_CHANGE_EVENTID,
	WMI_ROAM_EVENTID,
	WMI_SCAN_EVENTID,
	WMI_SERVICE_AVAILABLE_EVENTID,
	WMI_SERVICE_READY_EVENTID,
	WMI_SERVICE_READY_EXT2_EVENTID,
	WMI_SERVICE_READY_EXT_EVENTID,
	WMI_TBTTOFFSET_EXT_UPDATE_EVENTID,
	WMI_THERM_THROT_STATS_EVENTID,
	WMI_TWT_DISABLE_EVENTID,
	WMI_TWT_ENABLE_EVENTID,
	WMI_UPDATE_STATS_EVENTID,
	WMI_VDEV_DELETE_RESP_EVENTID,
	WMI_VDEV_INSTALL_KEY_COMPLETE_EVENTID,
	WMI_VDEV_START_RESP_EVENTID,
	WMI_VDEV_STOPPED_EVENTID,
	WMI_WOW_WAKEUP_HOST_EVENTID,
};
static const u16 a12_tags[] = {
	WMI_TAG_11D_NEW_COUNTRY_EVENT,
	WMI_TAG_ARRAY_BYTE,
	WMI_TAG_ARRAY_UINT32,
	WMI_TAG_CHAN_INFO_EVENT,
	WMI_TAG_GTK_OFFLOAD_STATUS_EVENT,
	WMI_TAG_HOST_SWFDA_EVENT,
	WMI_TAG_MGMT_RX_HDR,
	WMI_TAG_MGMT_TX_COMPL_EVENT,
	WMI_TAG_MLO_SETUP_COMPLETE_EVENT,
	WMI_TAG_MLO_TEARDOWN_COMPLETE,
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
	WMI_TAG_PER_CHAIN_RSSI_STATS,
	WMI_TAG_READY_EVENT,
	WMI_TAG_REG_CHAN_LIST_CC_EXT_EVENT,
	WMI_TAG_RFKILL_EVENT,
	WMI_TAG_ROAM_EVENT,
	WMI_TAG_SCAN_EVENT,
	WMI_TAG_SERVICE_AVAILABLE_EVENT,
	WMI_TAG_SERVICE_READY_EVENT,
	WMI_TAG_SERVICE_READY_EXT_EVENT,
	WMI_TAG_SOC_HAL_REG_CAPABILITIES,
	WMI_TAG_SOC_MAC_PHY_HW_MODE_CAPS,
	WMI_TAG_THERM_THROT_STATS_EVENT,
	WMI_TAG_TWT_DISABLE_COMPLETE_EVENT,
	WMI_TAG_TWT_ENABLE_COMPLETE_EVENT,
	WMI_TAG_VDEV_DELETE_RESP_EVENT,
	WMI_TAG_VDEV_INSTALL_KEY_COMPLETE_EVENT,
	WMI_TAG_VDEV_START_RESPONSE_EVENT,
	WMI_TAG_VDEV_STOPPED_EVENT,
};

static struct ath12k_base *g_ab;

/* the host interface: every service on pipe 0 (nothing is sent) */
static int a1x_map_service(struct ath12k_base *ab, u16 service_id,
			   u8 *ul_pipe, u8 *dl_pipe)
{
	*ul_pipe = 0;
	*dl_pipe = 0;
	return 0;
}

static const struct ath12k_hif_ops a1x_hif_ops = {
	.map_service_to_pipe = a1x_map_service,
};
static int g_kinds[3];

/* One buffer into a handler, the bytes behind it poisoned; the handler
 * consumes the buffer, our own hold keeps it from reuse meanwhile. */
static void a12_rx(int kind, const u8 *data, u32 len)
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
		ath12k_wmi_op_rx(g_ab, skb);
		break;
	case 1:
		ath12k_htc_rx_completion_handler(g_ab, skb);
		break;
	default:
		ath12k_dp_htt_htc_t2h_msg_handler(g_ab, skb);
		break;
	}
	local_bh_enable();
	atht_unpoison(tail, room);
	kfree_skb(skb);
	g_kinds[kind]++;
}

static u32 a12_wmi_event(u8 *b, u32 cap)
{
	u32 len = 4;
	int ntlv = atht_rand() % 6;

	put_unaligned_le32(a12_events[atht_rand() % ARRAY_SIZE(a12_events)] &
			   WMI_CMD_HDR_CMD_ID, b);
	for (int i = 0; i < ntlv && len + 4 < cap; i++) {
		u32 tl = atht_rand() % 4 ? atht_rand() % 128 :
			 atht_rand() % 1024;
		u16 tag = atht_rand() % 8 ? a12_tags[atht_rand() %
					     ARRAY_SIZE(a12_tags)] :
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
static u32 a12_reg_event(u8 *b, u32 cap)
{
	bool ext = 1 || atht_rand() % 2;
	u32 hl = ext ? sizeof(struct wmi_reg_chan_list_cc_ext_event) :
		 0;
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

void a12t_msgfuzz(void)
{
	static struct device *dev;
	int iters = atht_iters(100000);
	struct ath12k_base *ab;
	u8 *b = kmalloc(4096, GFP_KERNEL);

	T_ASSERT(b);
	if (!dev)
		dev = a1xt_device("0000:06:00.0");
	ab = ath12k_core_alloc(dev, 0, ATH12K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_params = a12t_hw_params(ATH12K_HW_WCN7850_HW20);
	ab->hw_rev = ATH12K_HW_WCN7850_HW20;
	T_EQ(ath12k_core_pre_init(ab), 0); /* memory profile (as probe) */
	/* the probe puts every device in a hardware group (one device, no
	 * radios registered here) */
	{
		static struct ath12k_hw_group ag;

		memset(&ag, 0, sizeof(ag));
		mutex_init(&ag.mutex);
		ag.num_devices = 1;
		ag.ab[0] = ab;
		ab->ag = &ag;
	}
	T_EQ(ath12k_wifi7_arch_init(ab), 0);
	ab->hif.ops = &a1x_hif_ops;
	T_EQ(ath12k_wmi_attach(ab), 0);
	T_EQ(ath12k_htc_init(ab), 0);
	init_completion(&ab->dp->htt_tgt_version_received);
	/* the peer tables of the data path (ath12k_dp_alloc sets them up
	 * before any HTT message can arrive) */
	spin_lock_init(&ab->dp->dp_lock);
	INIT_LIST_HEAD(&ab->dp->peers);
	mutex_init(&ab->dp->link_peer_rhash_tbl_lock);
	T_EQ(ath12k_dp_link_peer_rhash_tbl_init(ab->dp), 0);
	ab->htc.endpoint[1].service_id = ATH12K_HTC_SVC_ID_WMI_CONTROL;
	ab->htc.endpoint[1].ep_ops.ep_rx_complete = ath12k_wmi_op_rx;
	ab->htc.endpoint[2].service_id = ATH12K_HTC_SVC_ID_HTT_DATA_MSG;
	ab->htc.endpoint[2].ep_ops.ep_rx_complete =
		ath12k_dp_htt_htc_t2h_msg_handler;
	g_ab = ab;
	memset(g_kinds, 0, sizeof(g_kinds));
	for (int i = 0; i < iters; i++) {
		u32 len;

		/* WMI events straight into the receive function */
		len = a12_wmi_event(b, 4096);
		a12_rx(0, b, len);
		/* every 8th: a regulatory event with lying rule counts */
		if (i % 8 == 0) {
			len = a12_reg_event(b, 4096);
			a12_rx(0, b, len);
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
		a12_rx(1, b, len);

		/* HTT target-to-host messages */
		len = atht_rand() % 4 ? atht_rand() % 64 : atht_rand() % 1024;
		atht_fill(b, len);
		if (len)
			b[0] = (u8)(atht_rand() % 0x30);
		for (u32 o = 4; o + 4 <= len && atht_rand() % 2; o += 4)
			put_unaligned_le32(atht_rand() % 16, b + o);
		a12_rx(2, b, len);
	}
	kprintf("ath12k: %d WMI events, %d HTC frames, %d HTT messages\n",
	       g_kinds[0], g_kinds[1], g_kinds[2]);
	g_ab = NULL;
	ath12k_wmi_detach(ab);
	ath12k_dp_link_peer_rhash_tbl_destroy(ab->dp);
	ath12k_wifi7_arch_deinit(ab);
	ath12k_fw_unmap(ab);
	flush_workqueue(ab->workqueue);
	ab->ag = NULL;
	ath12k_core_free(ab);
	kfree(b);
}

/* ===========================================================================
 * A client connection end to end (conn_sim.c) over a model of the WMI
 * firmware, like ath11k's (a11_t_wmi.c).  The radio (WCN7850) is put
 * together the way core start and the hardware group start do it, with
 * the service-ready results filled in; the HTC sends are taken at link
 * time (--wrap=ath12k_htc_send): a WMI command goes to the model, which
 * checks it and answers what the driver waits for from its own worker.
 * The transmit engine takes what the driver queued on the TCL rings and
 * completes it on the WBM completion rings.
 * ======================================================================== */

#include "kernel/dev/nic/wireless/ath/ath12k/wifi7/hal_desc.h"
#include "kernel/dev/nic/wireless/ath/ath12k/wifi7/dp_tx.h"
#include "kernel/dev/nic/wireless/ath/ath12k/dp_peer.h"
#include "conn_sim.h"

int ath12k_wifi7_hw_init(struct ath12k_base *ab);
int __real_ath12k_htc_send(struct ath12k_htc *htc, enum ath12k_htc_ep_id eid,
			   struct sk_buff *skb);
int __wrap_ath12k_htc_send(struct ath12k_htc *htc, enum ath12k_htc_ep_id eid,
			   struct sk_buff *skb);

enum { Q_VCREATE = 1, Q_VSTART, Q_VUP, Q_VDOWN, Q_VSTOP, Q_VDELETE,
       Q_PCREATE, Q_PASSOC, Q_PDELETE, Q_KEY, Q_WMM, Q_SCAN };

#define QFW_VDEVS 16
#define QFW_PEERS 32

static struct {
	int errors;
	struct ath12k_base *ab;
	spinlock_t lock;
	struct sk_buff_head events;
	struct work_struct work;
	struct workqueue_struct *wq;
	struct {
		bool created, started, up, wmm_set;
		u32 type;
		struct wmi_wmm_params wmm[4];
	} vdev[QFW_VDEVS];
	struct {
		bool used, assoc;
		u32 vdev;
		u8 addr[ETH_ALEN];
	} peer[QFW_PEERS];
	u32 scan_id, scan_req_id, scan_vdev;
	bool scanning;
	u32 tcl_tail[DP_TCL_NUM_RING_MAX];
	int tx_done;
	struct {
		u8 kind;
		u32 a;
	} log[1024];
	int n;
} g_qfw;

static void qfw_err(const char *fmt, ...) __printf(1, 2);
static void qfw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_qfw.errors++;
}

static void qfw_log(u8 kind, u32 a)
{
	if (g_qfw.n < (int)ARRAY_SIZE(g_qfw.log)) {
		g_qfw.log[g_qfw.n].kind = kind;
		g_qfw.log[g_qfw.n].a = a;
		g_qfw.n++;
	}
}

static const char *qfw_name(u8 k)
{
	static const char *const n[] = { "?", "VDEV_CREATE", "VDEV_START",
		"VDEV_UP", "VDEV_DOWN", "VDEV_STOP", "VDEV_DELETE",
		"PEER_CREATE", "PEER_ASSOC", "PEER_DELETE", "INSTALL_KEY",
		"WMM_PARAMS", "START_SCAN" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void qfw_dump(int from)
{
	for (int i = from; i < g_qfw.n; i++)
		kprintf("    %3d %-14s %u\n", i, qfw_name(g_qfw.log[i].kind),
			g_qfw.log[i].a);
}

/* An event of one TLV, delivered from the worker. */
static void qfw_event(u32 id, u16 tag, const void *body, u32 len)
{
	struct sk_buff *skb = dev_alloc_skb(len + 16);
	__le32 h;

	T_ASSERT(skb);
	h = cpu_to_le32(FIELD_PREP(WMI_CMD_HDR_CMD_ID, id));
	skb_put_data(skb, &h, 4);
	h = cpu_to_le32(FIELD_PREP(WMI_TLV_TAG, tag) | FIELD_PREP(WMI_TLV_LEN, len));
	skb_put_data(skb, &h, 4);
	skb_put_data(skb, body, len);
	*(u32 *)skb->cb = 0;
	skb_queue_tail(&g_qfw.events, skb);
	queue_work(g_qfw.wq, &g_qfw.work);
}

struct qfw_htt {
	bool map;
	u8 vdev;
	u16 peer_id;
	u8 addr[ETH_ALEN];
};

/* HTT: the target's peer map/unmap (into the driver's handlers, from the
 * worker too) */
static void qfw_htt(bool map, u8 vdev, u16 peer_id, const u8 *addr)
{
	struct sk_buff *skb = dev_alloc_skb(sizeof(struct qfw_htt) + 16);
	struct qfw_htt *m;

	T_ASSERT(skb);
	m = skb_put_zero(skb, sizeof(*m));
	m->map = map;
	m->vdev = vdev;
	m->peer_id = peer_id;
	if (addr)
		memcpy(m->addr, addr, ETH_ALEN);
	*(u32 *)skb->cb = 1;
	skb_queue_tail(&g_qfw.events, skb);
	queue_work(g_qfw.wq, &g_qfw.work);
}

static void qfw_work(struct work_struct *work)
{
	struct sk_buff *skb;

	(void)work;
	while ((skb = skb_dequeue(&g_qfw.events))) {
		if (*(u32 *)skb->cb == 1) {
			struct qfw_htt *m = (void *)skb->data;

			if (m->map)
				ath12k_dp_link_peer_map_event(g_qfw.ab, m->vdev,
							      m->peer_id, m->addr,
							      0, m->peer_id);
			else
				ath12k_dp_link_peer_unmap_event(g_qfw.ab,
								m->peer_id);
			dev_kfree_skb(skb);
			continue;
		}
		local_bh_disable();
		ath12k_wmi_op_rx(g_qfw.ab, skb);
		local_bh_enable();
	}
}

static int qfw_peer(u32 vdev, const u8 *addr)
{
	for (int i = 0; i < QFW_PEERS; i++)
		if (g_qfw.peer[i].used && g_qfw.peer[i].vdev == vdev &&
		    ether_addr_equal(g_qfw.peer[i].addr, addr))
			return i;
	return -1;
}

static bool qfw_wmm_ok(const struct wmi_wmm_params *w)
{
	u32 cmin = le32_to_cpu(w->cwmin), cmax = le32_to_cpu(w->cwmax);
	u32 aifs = le32_to_cpu(w->aifs);

	return cmin && cmin <= cmax && !(cmin & (cmin + 1)) &&
	       !(cmax & (cmax + 1)) && aifs >= 1 && aifs <= 15;
}

static void qfw_cmd(u32 id, const u8 *c, u32 len)
{
	u32 vdev = len >= 8 ? get_unaligned_le32(c + 4) : 0;

	if (vdev >= QFW_VDEVS)
		vdev = 0;
	switch (id) {
	case WMI_VDEV_CREATE_CMDID: {
		const struct wmi_vdev_create_cmd *v = (const void *)c;

		if (g_qfw.vdev[vdev].created)
			qfw_err("vdev %u created twice", vdev);
		g_qfw.vdev[vdev].created = true;
		g_qfw.vdev[vdev].type = le32_to_cpu(v->vdev_type);
		qfw_log(Q_VCREATE, vdev);
		break;
	}
	case WMI_VDEV_DELETE_CMDID: {
		struct wmi_vdev_delete_resp_event ev = {
			.vdev_id = cpu_to_le32(vdev),
		};

		if (g_qfw.vdev[vdev].started)
			qfw_err("vdev %u deleted while started", vdev);
		memset(&g_qfw.vdev[vdev], 0, sizeof(g_qfw.vdev[vdev]));
		qfw_log(Q_VDELETE, vdev);
		qfw_event(WMI_VDEV_DELETE_RESP_EVENTID,
			  WMI_TAG_VDEV_DELETE_RESP_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_START_REQUEST_CMDID:
	case WMI_VDEV_RESTART_REQUEST_CMDID: {
		const struct wmi_vdev_start_request_cmd *v = (const void *)c;
		struct wmi_vdev_start_resp_event ev = {
			.vdev_id = cpu_to_le32(vdev),
			.resp_type = cpu_to_le32(id == WMI_VDEV_START_REQUEST_CMDID ?
						 WMI_VDEV_START_RESP_EVENT :
						 WMI_VDEV_RESTART_RESP_EVENT),
			.chain_mask = cpu_to_le32(3),
			.cfgd_tx_streams = cpu_to_le32(2),
			.cfgd_rx_streams = cpu_to_le32(2),
		};

		if (!g_qfw.vdev[vdev].created)
			qfw_err("start of vdev %u never created", vdev);
		if (id == WMI_VDEV_START_REQUEST_CMDID &&
		    g_qfw.vdev[vdev].started)
			qfw_err("vdev %u started twice", vdev);
		g_qfw.vdev[vdev].started = true;
		qfw_log(Q_VSTART, le32_to_cpu(v->beacon_interval));
		qfw_event(WMI_VDEV_START_RESP_EVENTID,
			  WMI_TAG_VDEV_START_RESPONSE_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_STOP_CMDID: {
		struct wmi_vdev_stopped_event ev = {
			.vdev_id = cpu_to_le32(vdev),
		};

		if (!g_qfw.vdev[vdev].started)
			qfw_err("stop of vdev %u not started", vdev);
		g_qfw.vdev[vdev].started = false;
		g_qfw.vdev[vdev].up = false;
		qfw_log(Q_VSTOP, vdev);
		qfw_event(WMI_VDEV_STOPPED_EVENTID, WMI_TAG_VDEV_STOPPED_EVENT,
			  &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_UP_CMDID: {
		const struct wmi_vdev_up_cmd *u = (const void *)c;
		u32 aid = le32_to_cpu(u->vdev_assoc_id);
		int pi;

		if (!g_qfw.vdev[vdev].started)
			qfw_err("vdev %u up while not started", vdev);
		if (g_qfw.vdev[vdev].type == WMI_VDEV_TYPE_STA) {
			if (!aid)
				qfw_err("station vdev %u up with AID 0", vdev);
			if (is_zero_ether_addr(u->vdev_bssid.addr))
				qfw_err("station vdev %u up without BSSID", vdev);
			pi = qfw_peer(vdev, u->vdev_bssid.addr);
			if (pi < 0 || !g_qfw.peer[pi].assoc)
				qfw_err("station vdev %u up without an associated peer of its BSSID",
					vdev);
			if (!g_qfw.vdev[vdev].wmm_set)
				qfw_err("station vdev %u up without WMM parameters", vdev);
			for (int a = 0; a < 4 && g_qfw.vdev[vdev].wmm_set; a++)
				if (!qfw_wmm_ok(&g_qfw.vdev[vdev].wmm[a]))
					qfw_err("station vdev %u up with invalid WMM parameters of AC %d",
						vdev, a);
		}
		g_qfw.vdev[vdev].up = true;
		qfw_log(Q_VUP, aid);
		break;
	}
	case WMI_VDEV_DOWN_CMDID:
		g_qfw.vdev[vdev].up = false;
		qfw_log(Q_VDOWN, vdev);
		break;
	case WMI_VDEV_SET_WMM_PARAMS_CMDID: {
		const struct wmi_vdev_set_wmm_params_cmd *w = (const void *)c;

		if (len < sizeof(*w))
			break;
		if (le32_to_cpu(w->wmm_param_type) != 0) {
			/* MU EDCA (exponents, AIFSN 0 .. 15) */
			for (int a = 0; a < 4; a++) {
				const struct wmi_wmm_params *m = &w->wmm_params[a];

				if (le32_to_cpu(m->cwmin) > 15 ||
				    le32_to_cpu(m->cwmax) > 15 ||
				    le32_to_cpu(m->cwmin) > le32_to_cpu(m->cwmax) ||
				    le32_to_cpu(m->aifs) > 15)
					qfw_err("MU EDCA of AC %d invalid", a);
			}
			qfw_log(Q_WMM, vdev);
			break;
		}
		for (int a = 0; a < 4; a++)
			g_qfw.vdev[vdev].wmm[a] = w->wmm_params[a];
		g_qfw.vdev[vdev].wmm_set = true;
		qfw_log(Q_WMM, vdev);
		break;
	}
	case WMI_PEER_CREATE_CMDID: {
		const struct wmi_peer_create_cmd *p = (const void *)c;
		int i;

		if (!g_qfw.vdev[vdev].created)
			qfw_err("peer on vdev %u never created", vdev);
		if (qfw_peer(vdev, p->peer_macaddr.addr) >= 0)
			qfw_err("peer %pM created twice", p->peer_macaddr.addr);
		for (i = 0; i < QFW_PEERS && g_qfw.peer[i].used; i++)
			;
		T_ASSERT(i < QFW_PEERS);
		g_qfw.peer[i].used = true;
		g_qfw.peer[i].assoc = false;
		g_qfw.peer[i].vdev = vdev;
		memcpy(g_qfw.peer[i].addr, p->peer_macaddr.addr, ETH_ALEN);
		qfw_log(Q_PCREATE, (u32)i);
		qfw_htt(true, (u8)vdev, (u16)(i + 1), p->peer_macaddr.addr);
		break;
	}
	case WMI_PEER_DELETE_CMDID: {
		const struct wmi_peer_delete_cmd *p = (const void *)c;
		struct wmi_peer_delete_resp_event ev = {
			.vdev_id = cpu_to_le32(vdev),
		};
		int i = qfw_peer(vdev, p->peer_macaddr.addr);

		if (i < 0) {
			qfw_err("delete of unknown peer %pM", p->peer_macaddr.addr);
			break;
		}
		g_qfw.peer[i].used = false;
		qfw_log(Q_PDELETE, (u32)i);
		ev.peer_macaddr = p->peer_macaddr;
		qfw_htt(false, (u8)vdev, (u16)(i + 1), NULL);
		qfw_event(WMI_PEER_DELETE_RESP_EVENTID,
			  WMI_TAG_PEER_DELETE_RESP_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_PEER_ASSOC_CMDID: {
		const struct wmi_peer_assoc_complete_cmd *p = (const void *)c;
		struct wmi_peer_assoc_conf_event ev = {};
		u32 pv;
		int i;

		if (len < sizeof(*p))
			break;
		pv = le32_to_cpu(p->vdev_id);
		i = qfw_peer(pv, p->peer_macaddr.addr);
		if (i < 0)
			qfw_err("association of unknown peer %pM", p->peer_macaddr.addr);
		if (!le32_to_cpu(p->peer_associd))
			qfw_err("peer %pM associated with AID 0", p->peer_macaddr.addr);
		if (!le32_to_cpu(p->num_peer_legacy_rates))
			qfw_err("peer %pM associated without legacy rates",
				p->peer_macaddr.addr);
		if (!le32_to_cpu(p->peer_listen_intval))
			qfw_err("peer %pM associated with listen interval 0",
				p->peer_macaddr.addr);
		if (i >= 0)
			g_qfw.peer[i].assoc = true;
		qfw_log(Q_PASSOC, le32_to_cpu(p->peer_associd));
		ev.vdev_id = p->vdev_id;
		ev.peer_macaddr = p->peer_macaddr;
		qfw_event(WMI_PEER_ASSOC_CONF_EVENTID,
			  WMI_TAG_PEER_ASSOC_CONF_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_VDEV_INSTALL_KEY_CMDID: {
		const struct wmi_vdev_install_key_cmd *k = (const void *)c;
		struct wmi_vdev_install_key_compl_event ev = {};
		u32 cipher, klen;
		bool del;
		int i;

		if (len < sizeof(*k))
			break;
		cipher = le32_to_cpu(k->key_cipher);
		klen = le32_to_cpu(k->key_len);
		del = cipher == WMI_CIPHER_NONE;
		i = qfw_peer(vdev, k->peer_macaddr.addr);
		if (i < 0)
			qfw_err("key %u for unknown peer %pM",
				le32_to_cpu(k->key_idx), k->peer_macaddr.addr);
		if (!del && !g_qfw.vdev[vdev].up)
			qfw_err("key %u on vdev %u not up",
				le32_to_cpu(k->key_idx), vdev);
		if (!del && (cipher != WMI_CIPHER_AES_CCM || klen != 16 ||
			     len < sizeof(*k) + 4 + klen))
			qfw_err("key %u: cipher %u length %u in %u bytes",
				le32_to_cpu(k->key_idx), cipher, klen, len);
		qfw_log(Q_KEY, del ? 0 : klen);
		ev.vdev_id = cpu_to_le32(vdev);
		ev.peer_macaddr = k->peer_macaddr;
		ev.key_idx = k->key_idx;
		ev.key_flags = k->key_flags;
		ev.status = cpu_to_le32(WMI_VDEV_INSTALL_KEY_COMPL_STATUS_SUCCESS);
		qfw_event(WMI_VDEV_INSTALL_KEY_COMPLETE_EVENTID,
			  WMI_TAG_VDEV_INSTALL_KEY_COMPLETE_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_START_SCAN_CMDID: {
		const struct wmi_start_scan_cmd *s = (const void *)c;
		struct wmi_scan_event ev = {
			.event_type = cpu_to_le32(WMI_SCAN_EVENT_STARTED),
			.reason = cpu_to_le32(WMI_SCAN_REASON_COMPLETED),
			.scan_id = s->scan_id,
			.scan_req_id = s->scan_req_id,
			.vdev_id = s->vdev_id,
		};

		g_qfw.scan_id = le32_to_cpu(s->scan_id);
		g_qfw.scan_req_id = le32_to_cpu(s->scan_req_id);
		g_qfw.scan_vdev = le32_to_cpu(s->vdev_id);
		g_qfw.scanning = true;
		qfw_log(Q_SCAN, g_qfw.scan_vdev);
		qfw_event(WMI_SCAN_EVENTID, WMI_TAG_SCAN_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_STOP_SCAN_CMDID: {
		struct wmi_scan_event ev = {
			.event_type = cpu_to_le32(WMI_SCAN_EVENT_COMPLETED),
			.reason = cpu_to_le32(WMI_SCAN_REASON_CANCELLED),
			.scan_id = cpu_to_le32(g_qfw.scan_id),
			.scan_req_id = cpu_to_le32(g_qfw.scan_req_id),
			.vdev_id = cpu_to_le32(g_qfw.scan_vdev),
		};

		if (g_qfw.scanning)
			qfw_event(WMI_SCAN_EVENTID, WMI_TAG_SCAN_EVENT, &ev,
				  sizeof(ev));
		g_qfw.scanning = false;
		break;
	}
	case WMI_MGMT_TX_SEND_CMDID: {
		const struct wmi_mgmt_send_cmd *m = (const void *)c;
		struct wmi_mgmt_tx_compl_event ev = {
			.desc_id = m->desc_id,
		};

		qfw_event(WMI_MGMT_TX_COMPLETION_EVENTID,
			  WMI_TAG_MGMT_TX_COMPL_EVENT, &ev, sizeof(ev));
		break;
	}
	default:
		break;
	}
}

int __wrap_ath12k_htc_send(struct ath12k_htc *htc, enum ath12k_htc_ep_id eid,
			   struct sk_buff *skb)
{
	struct ath12k_base *ab = htc->ab;

	if (!g_qfw.ab || ab != g_qfw.ab)
		return __real_ath12k_htc_send(htc, eid, skb);
	if (eid == ab->wmi_ab.wmi[0].eid && skb->len >= 4) {
		u32 id = FIELD_GET(WMI_CMD_HDR_CMD_ID,
				   get_unaligned_le32(skb->data));

		spin_lock_bh(&g_qfw.lock);
		qfw_cmd(id, skb->data + 4, skb->len - 4);
		spin_unlock_bh(&g_qfw.lock);
	}
	dev_kfree_skb_any(skb);
	return 0;
}

/* The peer the device finds for a station vdev's unicast frames: the
 * AP's (the vdev's only peer), by the id of its map event. */
static u16 qfw_ap_peer_id(void)
{
	u16 id = 0;

	spin_lock_bh(&g_qfw.lock);
	for (int i = 0; i < QFW_PEERS && !id; i++)
		if (g_qfw.peer[i].used)
			id = (u16)(i + 1);
	spin_unlock_bh(&g_qfw.lock);
	return id;
}

/* The transmit engine (see ath11k's): TCL data ring entries out,
 * acknowledged on the completion ring with the receiver's peer id (the
 * device does no cookie conversion here: the descriptor id rides in the
 * cookie). */
static void qfw_tx_engine(void)
{
	struct ath12k_base *ab = g_qfw.ab;
	struct ath12k_dp *dp = ath12k_ab_to_dp(ab);
	u16 peer_id = qfw_ap_peer_id();

	for (int r = 0; r < (int)ab->hw_params->max_tx_ring; r++) {
		struct hal_srng *tcl =
			&ab->hal.srng_list[dp->tx_ring[r].tcl_data_ring.ring_id];
		struct hal_srng *wbm =
			&ab->hal.srng_list[dp->tx_ring[r].tcl_comp_ring.ring_id];
		bool any = false;

		spin_lock_bh(&tcl->lock);
		while (g_qfw.tcl_tail[r] != tcl->u.src_ring.hp) {
			const struct hal_tcl_data_cmd *c = (const void *)
				(tcl->ring_base_vaddr + g_qfw.tcl_tail[r]);
			struct hal_wbm_completion_ring_tx *w;
			u32 i0 = le32_to_cpu(c->buf_addr_info.info0);
			u32 i1 = le32_to_cpu(c->buf_addr_info.info1);
			u64 pa = FIELD_GET(BUFFER_ADDR_INFO0_ADDR, i0) |
				 ((u64)FIELD_GET(BUFFER_ADDR_INFO1_ADDR, i1)
				  << HAL_ADDR_MSB_REG_SHIFT);
			u32 len = le32_get_bits(c->info2,
						HAL_TCL_DATA_CMD_INFO2_DATA_LEN);
			u32 hp = READ_ONCE(*wbm->u.dst_ring.hp_addr);

			if (!pa || pa + len > DMA_BIT_MASK(36) || !len)
				qfw_err("TCL descriptor: buffer 0x%llx length %u",
					(unsigned long long)pa, len);
			w = (void *)(wbm->ring_base_vaddr + hp);
			memset(w, 0, sizeof(*w));
			w->buf_va_hi = cpu_to_le32(FIELD_PREP(BUFFER_ADDR_INFO1_SW_COOKIE,
					FIELD_GET(BUFFER_ADDR_INFO1_SW_COOKIE, i1)));
			w->info0 = cpu_to_le32(FIELD_PREP(HAL_WBM_COMPL_TX_INFO0_REL_SRC_MODULE,
							  HAL_WBM_REL_SRC_MODULE_TQM) |
					       FIELD_PREP(HAL_WBM_COMPL_TX_INFO0_TQM_RELEASE_REASON,
							  HAL_WBM_TQM_REL_REASON_FRAME_ACKED));
			w->info3 = cpu_to_le32(FIELD_PREP(HAL_WBM_COMPL_TX_INFO3_PEER_ID,
							  peer_id));
			WRITE_ONCE(*wbm->u.dst_ring.hp_addr,
				   (hp + wbm->entry_size) % wbm->ring_size);
			g_qfw.tcl_tail[r] = (g_qfw.tcl_tail[r] + tcl->entry_size) %
					    tcl->ring_size;
			WRITE_ONCE(*tcl->u.src_ring.tp_addr, g_qfw.tcl_tail[r]);
			g_qfw.tx_done++;
			any = true;
		}
		spin_unlock_bh(&tcl->lock);
		if (any) {
			local_bh_disable();
			ath12k_wifi7_dp_tx_completion_handler(dp, r);
			local_bh_enable();
		}
	}
}

static int qfw_errors(void *ctx)
{
	(void)ctx;
	return g_qfw.errors;
}

static void qfw_pump(void *ctx)
{
	(void)ctx;
	flush_workqueue(g_qfw.wq);
	qfw_tx_engine();
}

static void qfw_scan_done(void *ctx)
{
	struct wmi_scan_event ev = {
		.event_type = cpu_to_le32(WMI_SCAN_EVENT_COMPLETED),
		.reason = cpu_to_le32(WMI_SCAN_REASON_COMPLETED),
	};

	(void)ctx;
	spin_lock_bh(&g_qfw.lock);
	ev.scan_id = cpu_to_le32(g_qfw.scan_id);
	ev.scan_req_id = cpu_to_le32(g_qfw.scan_req_id);
	ev.vdev_id = cpu_to_le32(g_qfw.scan_vdev);
	g_qfw.scanning = false;
	qfw_event(WMI_SCAN_EVENTID, WMI_TAG_SCAN_EVENT, &ev, sizeof(ev));
	spin_unlock_bh(&g_qfw.lock);
}

static void qfw_expect(int from, const u8 *k, int n, const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_qfw.n; i++)
			if (g_qfw.log[i].kind == k[s]) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				qfw_name(k[s]));
			qfw_dump(from);
			T_ASSERT(found);
		}
	}
}

static struct ieee80211_regdomain *qfw_regd(void)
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

static u32 qfw_rr(struct ath12k_base *ab, u32 addr)
{
	(void)ab;
	(void)addr;
	return 0;
}

static void qfw_wr(struct ath12k_base *ab, u32 addr, u32 v)
{
	(void)ab;
	(void)addr;
	(void)v;
}

static const struct ath12k_hif_ops qfw_hif_ops = {
	.read32 = qfw_rr,
	.write32 = qfw_wr,
	.map_service_to_pipe = a1x_map_service,
};

void a12t_connect(void)
{
	static struct cs_dev d;
	static struct ath12k_hw_group ag;
	static const u8 mac[ETH_ALEN] = { 0x00, 0x03, 0x7f, 0x12, 0x78, 0x50 };
	/* at the channel assignment the vdev started, the AP's peer, its
	 * WMM parameters, the peer associated, the vdev up, the keys; the
	 * peer deleted, the vdev down and stopped */
	static const u8 conn[] = { Q_VSTART, Q_PCREATE, Q_WMM, Q_PASSOC, Q_VUP,
				   Q_KEY, Q_KEY };
	static const u8 disc[] = { Q_PDELETE, Q_VDOWN, Q_VSTOP };
	/* chips that start the vdev late (vdev_start_delay, WCN7850): at the
	 * AP peer's creation; at the disconnection the vdev down, stopped,
	 * the peer deleted */
	static const u8 conn_d[] = { Q_PCREATE, Q_VSTART, Q_WMM, Q_PASSOC,
				     Q_VUP, Q_KEY, Q_KEY };
	static const u8 disc_d[] = { Q_VDOWN, Q_VSTOP, Q_PDELETE };
	bool late;
	/* and WPA3-Personal last: SAE, MFP, the integrity group key */
	struct cs_ap *aps[4] = { &cs_ap24, &cs_ap5, &cs_ap24, &cs_ap5 };
	struct device *dev = a1xt_device("0000:07:00.0");
	struct ath12k_pdev_cap *cap;
	struct ath12k_base *ab;
	struct ieee80211_hw *hw;
	struct net_device *nd;

	ab = ath12k_core_alloc(dev, 0, ATH12K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_rev = ATH12K_HW_WCN7850_HW20;
	T_EQ(ath12k_wifi7_hw_init(ab), 0);
	ab->hif.ops = &qfw_hif_ops;
	T_EQ(ath12k_core_pre_init(ab), 0);
	memset(&ag, 0, sizeof(ag));
	mutex_init(&ag.mutex);
	ag.num_devices = 1;
	ag.ab[0] = ab;
	ab->ag = &ag;
	T_EQ(ath12k_hal_srng_init(ab), 0);
	T_EQ(ath12k_wifi7_arch_init(ab), 0);
	memset(&g_qfw, 0, sizeof(g_qfw));
	spin_lock_init(&g_qfw.lock);
	skb_queue_head_init(&g_qfw.events);
	INIT_WORK(&g_qfw.work, qfw_work);
	g_qfw.wq = alloc_ordered_workqueue("a12fw", 0);
	T_ASSERT(g_qfw.wq);
	g_qfw.ab = ab;
	/* what core start learned from the service-ready events */
	T_EQ(ath12k_wmi_attach(ab), 0);
	T_EQ(ath12k_htc_init(ab), 0);
	ab->wmi_ab.wmi[0].eid = 1;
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
	cap->supported_bands = WMI_HOST_WLAN_2GHZ_CAP | WMI_HOST_WLAN_5GHZ_CAP;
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
	ab->default_regd[0] = qfw_regd();
	/* the frequency ranges of the regulatory channel-list event (the
	 * rules of qfw_regd) */
	ab->reg_freq_2ghz.start_freq = 2402;
	ab->reg_freq_2ghz.end_freq = 2472;
	ab->reg_freq_5ghz.start_freq = 5170;
	ab->reg_freq_5ghz.end_freq = 5835;
	/* services the firmware announces (the multiple-BSSID parameters
	 * travel with the vdev start: no BSS needed at the vdev's creation,
	 * as for the scan vdev) */
	set_bit(WMI_TLV_SERVICE_MBSS_PARAM_IN_VDEV_START_SUPPORT,
		ab->wmi_ab.svc_map);
	T_EQ(ath12k_dp_cmn_device_init(ath12k_ab_to_dp(ab)), 0);
	T_EQ(ath12k_link_sta_rhash_tbl_init(ab), 0);
	/* the hardware group start: the radio, its registration, the data
	 * path of the device */
	T_EQ(ath12k_mac_allocate(&ag), 0);
	T_EQ(ath12k_mac_register(&ag), 0);
	T_EQ(ath12k_dp_pdev_alloc(ab), 0);
	hw = ag.ah[0]->hw;
	nd = atht_first_netdev(hw);
	T_ASSERT(nd);
	memset(&d, 0, sizeof(d));
	d.name = "ath12k (WCN7850)";
	d.hw = hw;
	d.ndev = nd;
	d.pump = qfw_pump;
	d.scan_done = qfw_scan_done;
	d.fw_errors = qfw_errors;
	d.netif_count = atht_netif_count;
	cs_attach(&d);
	T_ASSERT(cs_can_sae());
	for (int a = 0; a < 4; a++) {
		int from = g_qfw.n, mid = from, keys = 0;

		if (a == 3)
			cs_connection_sae(aps[a]);
		else
			cs_connection(aps[a]);
		kprintf("  ath12k: firmware commands:\n");
		qfw_dump(from);
		late = ab->hw_params->vdev_start_delay;
		qfw_expect(from, late ? conn_d : conn, ARRAY_SIZE(conn),
			   "connection");
		for (int i = g_qfw.n - 1; i >= from; i--)
			if (g_qfw.log[i].kind == Q_KEY && g_qfw.log[i].a) {
				mid = i;
				break;
			}
		qfw_expect(mid, late ? disc_d : disc, ARRAY_SIZE(disc),
			   "disconnection");
		for (int i = from; i < mid + 1; i++)
			keys += g_qfw.log[i].kind == Q_KEY && g_qfw.log[i].a;
		T_EQ(keys, 2);
		T_EQ(g_qfw.errors, 0);
	}
	kprintf("  ath12k: %d frames through the TCL rings\n", g_qfw.tx_done);
	T_ASSERT(g_qfw.tx_done > 0);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, 0), 0);
	rtnl_unlock();
	cs_detach();
	flush_workqueue(g_qfw.wq);
	/* (the radio stays registered: the process ends with the test) */
}

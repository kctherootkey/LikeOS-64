/* Host test of ath10k (host/test-wifi.sh ath): PCI table -> hardware
 * parameters -> firmware/board names; the firmware-N.bin element parser,
 * the board-2.bin parser and the code swap parser over every real file and
 * mutated images; and the driver over a fake host interface with a fake
 * QCA6174 firmware (BMI, HTC, WMI-TLV, HTT), through registration, a scan
 * from nl80211, a firmware crash with restart and hostile messages.
 * ath10k/core.c is part of this unit for its static parsers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath10k/core.c"
#include "kernel/dev/nic/wireless/ath/ath10k/wmi-tlv.h"
#include "kernel/dev/nic/wireless/ath/ath10k/targaddrs.h"
#include "ath_test.h"

int wl_init_ath10k_pci_init(void);
extern const void *const *atht_dmi_structs;

/* ===========================================================================
 * PCI table -> hardware parameters -> firmware files
 * ======================================================================== */

/* The newest firmware-N.bin of a directory the host/bundle has, as the
 * driver searches (API 6 down to 2); "" when none. */
static void newest_fw(const char *dir, char *out, size_t cap)
{
	out[0] = 0;
	for (int api = ATH10K_FW_API_MAX; api >= ATH10K_FW_API_MIN; api--) {
		char name[128];
		unsigned long len;
		void *d;

		snprintf(name, sizeof(name), "%s/%s-%d.bin", dir,
			 ATH10K_FW_FILE_BASE, api);
		d = atht_fw_read(name, &len);
		if (d) {
			atht_fw_free(d);
			snprintf(out, cap, "%s", name);
			return;
		}
	}
}

void ath10kt_tables(void)
{
	const struct wl_pci_driver *drv =
		atht_pci_driver(wl_init_ath10k_pci_init);
	const struct pci_device_id *id;
	int n = 0, nhw = 0;

	T_ASSERT(drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		bool found = false;

		/* every PCI ID has hardware parameters on the PCI bus with
		 * its firmware directory; the newest firmware and a board
		 * file are listed for the image and present */
		for (size_t i = 0; i < ARRAY_SIZE(ath10k_hw_params_list); i++) {
			const struct ath10k_hw_params *hw =
				&ath10k_hw_params_list[i];
			char fw[160], b1[160], b2[160];
			unsigned long len;
			void *d1, *d2;

			if (hw->dev_id != id->device ||
			    hw->bus != ATH10K_BUS_PCI)
				continue;
			found = true;
			nhw++;
			newest_fw(hw->fw.dir, fw, sizeof(fw));
			T_ASSERT(fw[0]);
			T_ASSERT(atht_fw_listed(fw));
			snprintf(b1, sizeof(b1), "%s/%s", hw->fw.dir,
				 ATH10K_BOARD_DATA_FILE);
			snprintf(b2, sizeof(b2), "%s/%s", hw->fw.dir,
				 ATH10K_BOARD_API2_FILE);
			d1 = atht_fw_read(b1, &len);
			d2 = atht_fw_read(b2, &len);
			T_ASSERT(d1 || d2);
			if (d1)
				T_ASSERT(atht_fw_listed(b1));
			if (d2)
				T_ASSERT(atht_fw_listed(b2));
			atht_fw_free(d1);
			atht_fw_free(d2);
			kprintf("ath10k: %04x:%04x %-26s -> %s%s%s\n",
				id->vendor, id->device, hw->name, fw,
				d2 ? " board-2.bin" : "", d1 ? " board.bin" : "");
		}
		T_ASSERT(found);
		n++;
	}
	T_EQ(n, 9);
	kprintf("ath10k: %d PCI IDs, %d hardware parameter sets\n", n, nhw);
}

/* ===========================================================================
 * The fake device: host interface + firmware
 * ======================================================================== */

#define FW_EP_MAX ATH10K_HTC_EP_COUNT
#define FW_CREDITS 32
#define FW_CREDIT_SIZE 2048

static const u8 g_mac[ETH_ALEN] = { 0x00, 0x03, 0x7f, 0x10, 0x61, 0x74 };
static const u8 g_ap[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

struct fw_msg {
	struct list_head list;
	struct sk_buff *skb; /* the host's buffer, completed after reading */
	u8 pipe;
	u32 len;
	u8 data[];
};

/* target memory and SoC registers, word-granular */
#define FW_MEM_SLOTS 4096
struct fw_word {
	u32 addr;
	u32 val;
	bool used;
};

static struct {
	struct ath10k *ar;
	struct device *dev;
	/* host -> target queue */
	spinlock_t lock;
	struct list_head queue;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct mutex rx_mtx; /* one receive path, as one copy engine */
	bool started;
	/* HTC */
	u8 next_eid;
	u16 svc[FW_EP_MAX];
	u8 eid_wmi, eid_htt;
	/* firmware behaviour switches */
	bool mute; /* nothing answers (a dead firmware) */
	bool no_scan_complete; /* the test completes scans itself */
	/* what the host asked for */
	int n_boots, n_bmi_done, n_init, n_scan_start, n_scan_stop,
	    n_suspend, n_vdev_create, n_echo, n_htt_ver, n_unknown_wmi;
	u32 scan_id, scan_vdev;
	struct fw_word mem[FW_MEM_SLOTS];
} g_fw;

static struct fw_word *mem_slot(u32 addr, bool create)
{
	u32 h = (addr >> 2) * 2654435761u;

	for (u32 i = 0; i < FW_MEM_SLOTS; i++) {
		struct fw_word *w = &g_fw.mem[(h + i) % FW_MEM_SLOTS];

		if (w->used && w->addr == addr)
			return w;
		if (!w->used) {
			if (!create)
				return NULL;
			w->used = true;
			w->addr = addr;
			w->val = 0;
			return w;
		}
	}
	return NULL;
}

static u32 mem_read(u32 addr)
{
	struct fw_word *w = mem_slot(addr & ~3u, false);

	return w ? w->val : 0;
}

static void mem_write(u32 addr, u32 val)
{
	struct fw_word *w = mem_slot(addr & ~3u, true);

	if (w)
		w->val = val;
}

/* ---- BMI ---- */

static int ft_bmi(struct ath10k *ar, void *req, u32 req_len, void *resp,
		  u32 *resp_len)
{
	struct bmi_cmd *cmd = req;
	union bmi_resp *r = resp;
	u32 id, addr, len, i;

	T_ASSERT(req_len >= sizeof(cmd->id));
	id = __le32_to_cpu(cmd->id);
	switch (id) {
	case BMI_DONE:
		g_fw.n_bmi_done++;
		return 0;
	case BMI_GET_TARGET_INFO:
		T_ASSERT(r && resp_len && *resp_len >= 12);
		r->get_target_info.len = __cpu_to_le32(12);
		r->get_target_info.version =
			__cpu_to_le32(QCA6174_HW_3_0_VERSION);
		r->get_target_info.type = __cpu_to_le32(0);
		*resp_len = 12;
		return 0;
	case BMI_READ_MEMORY:
		addr = __le32_to_cpu(cmd->read_mem.addr);
		len = __le32_to_cpu(cmd->read_mem.len);
		T_ASSERT(r && resp_len && len <= BMI_MAX_DATA_SIZE &&
			 len <= *resp_len);
		for (i = 0; i < len; i += 4) {
			u32 v = mem_read(addr + i);

			memcpy(r->read_mem.payload + i, &v, min(4u, len - i));
		}
		*resp_len = len;
		return 0;
	case BMI_WRITE_MEMORY:
		addr = __le32_to_cpu(cmd->write_mem.addr);
		len = __le32_to_cpu(cmd->write_mem.len);
		T_ASSERT(len <= BMI_MAX_DATA_SIZE &&
			 req_len >= 12 + len);
		/* words only (host interest items, clock setup) */
		for (i = 0; len <= 64 && i + 4 <= len; i += 4) {
			u32 v;

			memcpy(&v, cmd->write_mem.payload + i, 4);
			mem_write(addr + i, v);
		}
		return 0;
	case BMI_EXECUTE:
		T_ASSERT(r && resp_len);
		/* no board id in the OTP: the board file is chosen by the
		 * PCI ids; the calibration run succeeds */
		r->execute.result = __cpu_to_le32(
			(__le32_to_cpu(cmd->execute.param) &
			 (BMI_PARAM_GET_EEPROM_BOARD_ID |
			  BMI_PARAM_GET_FLASH_BOARD_ID)) ? 1 : 0);
		*resp_len = sizeof(r->execute);
		return 0;
	case BMI_READ_SOC_REGISTER:
		T_ASSERT(r && resp_len);
		r->read_soc_reg.value =
			__cpu_to_le32(mem_read(__le32_to_cpu(cmd->read_soc_reg.addr)));
		*resp_len = sizeof(r->read_soc_reg);
		return 0;
	case BMI_WRITE_SOC_REGISTER:
		mem_write(__le32_to_cpu(cmd->write_soc_reg.addr),
			  __le32_to_cpu(cmd->write_soc_reg.value));
		return 0;
	case BMI_LZ_STREAM_START:
	case BMI_LZ_DATA:
	case BMI_SET_APP_START:
		return 0;
	default:
		test_bug("unexpected BMI command", __FILE__, __LINE__, __func__);
	}
	return -EIO;
}

/* ---- target -> host ---- */

struct msgb {
	u8 buf[4096];
	u32 len;
};

static void mb_start(struct msgb *m, u8 eid)
{
	memset(m->buf, 0, sizeof(struct ath10k_htc_hdr));
	m->buf[0] = eid;
	m->len = sizeof(struct ath10k_htc_hdr);
}

static void *mb_put(struct msgb *m, const void *d, u32 len)
{
	void *p = m->buf + m->len;

	T_ASSERT(m->len + len <= sizeof(m->buf));
	if (d)
		memcpy(p, d, len);
	else
		memset(p, 0, len);
	m->len += len;
	return p;
}

static void mb_wmi(struct msgb *m, u32 event_id)
{
	__le32 id = __cpu_to_le32(event_id);

	mb_start(m, g_fw.eid_wmi);
	mb_put(m, &id, 4);
}

static void *mb_tlv(struct msgb *m, u16 tag, const void *d, u16 len)
{
	struct wmi_tlv t = { .tag = __cpu_to_le16(tag),
			     .len = __cpu_to_le16(len) };
	void *p;

	mb_put(m, &t, sizeof(t));
	p = mb_put(m, d, len);
	return p;
}

/* Hand one buffer to the host's receive path as the copy engine would. */
static void rx_raw(const void *data, u32 len)
{
	struct sk_buff *skb = dev_alloc_skb(len + 32);

	T_ASSERT(skb);
	skb_put_data(skb, data, len);
	mutex_lock(&g_fw.rx_mtx);
	local_bh_disable();
	ath10k_htc_rx_completion_handler(g_fw.ar, skb);
	local_bh_enable();
	mutex_unlock(&g_fw.rx_mtx);
}

static void mb_send(struct msgb *m)
{
	struct ath10k_htc_hdr *h = (void *)m->buf;

	h->len = __cpu_to_le16(m->len - sizeof(*h));
	rx_raw(m->buf, m->len);
}

static void fw_credits(u8 eid, u8 credits)
{
	struct msgb m;
	struct ath10k_htc_hdr *h;
	u8 rec[8] = { ATH10K_HTC_RECORD_CREDITS, 4, 0, 0, eid, credits, 0, 0 };

	mb_start(&m, ATH10K_HTC_EP_0);
	mb_put(&m, rec, sizeof(rec));
	h = (void *)m.buf;
	h->flags = ATH10K_HTC_FLAG_TRAILER_PRESENT;
	h->trailer_len = sizeof(rec);
	mb_send(&m);
}

static void fw_htc_ctrl(u16 msg_id, const void *body, u32 len)
{
	struct msgb m;
	__le16 id = __cpu_to_le16(msg_id);

	mb_start(&m, ATH10K_HTC_EP_0);
	mb_put(&m, &id, 2);
	if (len)
		mb_put(&m, body, len);
	mb_send(&m);
}

static void fw_ready(void)
{
	struct ath10k_htc_ready r = {
		.credit_count = __cpu_to_le16(FW_CREDITS),
		.credit_size = __cpu_to_le16(FW_CREDIT_SIZE),
		.max_endpoints = FW_EP_MAX,
	};

	fw_htc_ctrl(ATH10K_HTC_MSG_READY_ID, &r, sizeof(r));
}

/* the ABI the driver checks (WMI_TLV_ABI_* of wmi-tlv.c) */
#define T_ABI_VER0 0x01000000
#define T_ABI_VER_NS0 0x5F414351
#define T_ABI_VER_NS1 0x00004C4D

static const struct wmi_tlv_abi_version g_abi = {
	.abi_ver0 = __cpu_to_le32(T_ABI_VER0),
	.abi_ver_ns0 = __cpu_to_le32(T_ABI_VER_NS0),
	.abi_ver_ns1 = __cpu_to_le32(T_ABI_VER_NS1),
};

static void fw_service_ready(void)
{
	struct msgb m;
	struct wmi_tlv_svc_rdy_ev ev = {};
	struct hal_reg_capabilities reg = {};
	__le32 bmap[WMI_TLV_MAX_SERVICE / 32] = {};

	ev.fw_build_vers = __cpu_to_le32(0x0644);
	ev.abi = g_abi;
	ev.phy_capability = __cpu_to_le32(WHAL_WLAN_11A_CAPABILITY |
					  WHAL_WLAN_11G_CAPABILITY);
	ev.num_rf_chains = __cpu_to_le32(2);
	ev.ht_cap_info = __cpu_to_le32(WMI_HT_CAP_ENABLED |
				       WMI_HT_CAP_HT20_SGI |
				       WMI_HT_CAP_HT40_SGI |
				       WMI_HT_CAP_RX_STBC |
				       WMI_HT_CAP_LDPC);
	ev.vht_cap_info = __cpu_to_le32(0x339959b2);
	ev.vht_supp_mcs = __cpu_to_le32(0xfffa);
	ev.hw_max_tx_power = __cpu_to_le32(60);
	ev.max_num_scan_chans = __cpu_to_le32(64);
	reg.eeprom_rd = __cpu_to_le32(0x0); /* default: US */
	reg.low_2ghz_chan = __cpu_to_le32(2312);
	reg.high_2ghz_chan = __cpu_to_le32(2732);
	reg.low_5ghz_chan = __cpu_to_le32(4920);
	reg.high_5ghz_chan = __cpu_to_le32(5825);
	mb_wmi(&m, WMI_TLV_SERVICE_READY_EVENTID);
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_SERVICE_READY_EVENT, &ev, sizeof(ev));
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_HAL_REG_CAPABILITIES, &reg, sizeof(reg));
	mb_tlv(&m, WMI_TLV_TAG_ARRAY_UINT32, bmap, sizeof(bmap));
	mb_tlv(&m, WMI_TLV_TAG_ARRAY_STRUCT, NULL, 0);
	mb_send(&m);
}

static void fw_wmi_ready(void)
{
	struct msgb m;
	struct wmi_tlv_rdy_ev ev = {};

	ev.abi = g_abi;
	memcpy(ev.mac_addr.addr, g_mac, ETH_ALEN);
	mb_wmi(&m, WMI_TLV_READY_EVENTID);
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_READY_EVENT, &ev, sizeof(ev));
	mb_send(&m);
}

static void fw_echo(u32 value)
{
	struct msgb m;
	struct wmi_echo_event ev = { .value = __cpu_to_le32(value) };

	mb_wmi(&m, WMI_TLV_ECHO_EVENTID);
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_ECHO_EVENT, &ev, sizeof(ev));
	mb_send(&m);
}

static void fw_scan_event(u32 type, u32 reason, u32 freq)
{
	struct msgb m;
	struct wmi_scan_event ev = {
		.event_type = __cpu_to_le32(type),
		.reason = __cpu_to_le32(reason),
		.channel_freq = __cpu_to_le32(freq),
		.scan_req_id = __cpu_to_le32(1),
		.scan_id = __cpu_to_le32(g_fw.scan_id),
		.vdev_id = __cpu_to_le32(g_fw.scan_vdev),
	};

	mb_wmi(&m, WMI_TLV_SCAN_EVENTID);
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_SCAN_EVENT, &ev, sizeof(ev));
	mb_send(&m);
}

/* A beacon of the test AP (SSID "athtest", channel 6) on the management
 * receive path. */
static int beacon(u8 *f)
{
	static const u8 ies[] = { 0, 7, 'a', 't', 'h', 't', 'e', 's', 't',
				  1, 8, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12,
				  0x18, 0x24, 3, 1, 6 };
	struct ieee80211_mgmt *mg = (void *)f;
	int len = offsetof(struct ieee80211_mgmt, u.beacon.variable);

	memset(f, 0, len);
	mg->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
					IEEE80211_STYPE_BEACON);
	eth_broadcast_addr(mg->da);
	memcpy(mg->sa, g_ap, ETH_ALEN);
	memcpy(mg->bssid, g_ap, ETH_ALEN);
	mg->u.beacon.beacon_int = cpu_to_le16(100);
	mg->u.beacon.capab_info = cpu_to_le16(WLAN_CAPABILITY_ESS);
	memcpy(f + len, ies, sizeof(ies));
	return len + (int)sizeof(ies);
}

static void fw_mgmt_rx(const u8 *frame, u32 flen, u32 chan)
{
	struct msgb m;
	struct wmi_tlv_mgmt_rx_ev ev = {
		.channel = __cpu_to_le32(chan),
		.snr = __cpu_to_le32(40),
		.rate = __cpu_to_le32(1000),
		.phy_mode = __cpu_to_le32(MODE_11G),
		.buf_len = __cpu_to_le32(flen),
	};

	mb_wmi(&m, WMI_TLV_MGMT_RX_EVENTID);
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_MGMT_RX_HDR, &ev, sizeof(ev));
	mb_tlv(&m, WMI_TLV_TAG_ARRAY_BYTE, frame, (u16)ALIGN(flen, 4));
	mb_send(&m);
}

static void fw_htt_version(void)
{
	struct msgb m;
	/* message type, then minor 0, major 3 */
	u8 conf[4] = { HTT_TLV_T2H_MSG_TYPE_VERSION_CONF, 0, 3, 0 };

	mb_start(&m, g_fw.eid_htt);
	mb_put(&m, conf, sizeof(conf));
	mb_send(&m);
}

/* ---- host -> target ---- */

static void fw_handle_ctrl(const u8 *p, u32 len)
{
	const struct ath10k_htc_msg *msg = (const void *)p;
	struct ath10k_htc_conn_svc_response r = {};
	u16 id, svc;

	T_ASSERT(len >= 2);
	id = __le16_to_cpu(msg->hdr.message_id);
	switch (id) {
	case ATH10K_HTC_MSG_CONNECT_SERVICE_ID:
		svc = __le16_to_cpu(msg->connect_service.service_id);
		T_ASSERT(g_fw.next_eid < FW_EP_MAX);
		r.service_id = __cpu_to_le16(svc);
		r.status = ATH10K_HTC_CONN_SVC_STATUS_SUCCESS;
		r.eid = g_fw.next_eid++;
		r.max_msg_size = __cpu_to_le16(FW_CREDIT_SIZE);
		g_fw.svc[r.eid] = svc;
		if (svc == ATH10K_HTC_SVC_ID_WMI_CONTROL)
			g_fw.eid_wmi = r.eid;
		if (svc == ATH10K_HTC_SVC_ID_HTT_DATA_MSG)
			g_fw.eid_htt = r.eid;
		fw_htc_ctrl(ATH10K_HTC_MSG_CONNECT_SERVICE_RESP_ID, &r,
			    sizeof(r));
		break;
	case ATH10K_HTC_MSG_SETUP_COMPLETE_EX_ID:
	case ATH10K_HTC_MSG_SETUP_COMPLETE_ID:
		/* the firmware has booted: its capabilities */
		fw_service_ready();
		break;
	default:
		break;
	}
}

/* the connection test's firmware model (validation and the answers a
 * connection needs) */
static void (*g_wmi_hook)(u32 id, const u8 *body, u32 len);

static void fw_handle_wmi(const u8 *p, u32 len)
{
	u32 id, tlv_off = 4 + 4;
	const struct wmi_tlv *t = (const void *)(p + 4);

	T_ASSERT(len >= 4);
	id = MS(get_unaligned_le32(p), WMI_CMD_HDR_CMD_ID);
	if (g_wmi_hook)
		g_wmi_hook(id, p + 4, len - 4);
	switch (id) {
	case WMI_TLV_INIT_CMDID:
		g_fw.n_init++;
		fw_wmi_ready();
		break;
	case WMI_TLV_ECHO_CMDID:
		g_fw.n_echo++;
		T_ASSERT(len >= tlv_off + 4);
		fw_echo(get_unaligned_le32(p + tlv_off));
		break;
	case WMI_TLV_PDEV_SUSPEND_CMDID:
		g_fw.n_suspend++;
		fw_htc_ctrl(ATH10K_HTC_MSG_SEND_SUSPEND_COMPLETE, NULL, 0);
		break;
	case WMI_TLV_VDEV_CREATE_CMDID:
		g_fw.n_vdev_create++;
		break;
	case WMI_TLV_START_SCAN_CMDID:
		g_fw.n_scan_start++;
		T_ASSERT(len >= tlv_off + sizeof(struct wmi_start_scan_common));
		T_EQ(__le16_to_cpu(t->tag), WMI_TLV_TAG_STRUCT_START_SCAN_CMD);
		g_fw.scan_id = get_unaligned_le32(p + tlv_off);
		g_fw.scan_vdev = get_unaligned_le32(p + tlv_off + 8);
		fw_scan_event(WMI_SCAN_EVENT_STARTED, WMI_SCAN_REASON_COMPLETED, 0);
		fw_scan_event(WMI_SCAN_EVENT_FOREIGN_CHANNEL,
			      WMI_SCAN_REASON_COMPLETED, 2437);
		break;
	case WMI_TLV_STOP_SCAN_CMDID:
		g_fw.n_scan_stop++;
		fw_scan_event(WMI_SCAN_EVENT_COMPLETED,
			      WMI_SCAN_REASON_CANCELLED, 0);
		break;
	default:
		/* parameters and configuration: no answer */
		break;
	}
}

static void fw_handle_htt(const u8 *p, u32 len)
{
	T_ASSERT(len >= 1);
	if (p[0] == HTT_H2T_MSG_TYPE_VERSION_REQ) {
		g_fw.n_htt_ver++;
		fw_htt_version();
	}
}

static void fw_handle(struct fw_msg *msg)
{
	const struct ath10k_htc_hdr *h = (const void *)msg->data;
	const u8 *p = msg->data + sizeof(*h);
	u32 len;
	u8 eid;

	T_ASSERT(msg->len >= sizeof(*h));
	eid = h->eid;
	len = __le16_to_cpu(h->len);
	T_ASSERT(len + sizeof(*h) <= msg->len);
	T_ASSERT(eid < FW_EP_MAX);
	if (g_fw.mute)
		return;
	if (eid == ATH10K_HTC_EP_0)
		fw_handle_ctrl(p, len);
	else if (eid == g_fw.eid_wmi && g_fw.eid_wmi)
		fw_handle_wmi(p, len);
	else if (eid == g_fw.eid_htt && g_fw.eid_htt)
		fw_handle_htt(p, len);
	/* the credits of a credit-controlled endpoint come back */
	if (eid == g_fw.eid_wmi && g_fw.eid_wmi)
		fw_credits(eid, (u8)DIV_ROUND_UP(msg->len, FW_CREDIT_SIZE));
}

static void fw_work(struct work_struct *work)
{
	struct fw_msg *msg;

	(void)work;
	for (;;) {
		spin_lock_bh(&g_fw.lock);
		msg = list_first_entry_or_null(&g_fw.queue, struct fw_msg,
					       list);
		if (msg)
			list_del(&msg->list);
		spin_unlock_bh(&g_fw.lock);
		if (!msg)
			break;
		/* the copy engine reports the send done (HTT data frames
		 * complete through the HTT completion indication instead) */
		if (msg->skb) {
			local_bh_disable();
			ath10k_htc_tx_completion_handler(g_fw.ar, msg->skb);
			local_bh_enable();
		}
		fw_handle(msg);
		kfree(msg);
	}
}

static void fw_flush(void)
{
	flush_workqueue(g_fw.wq);
}

/* ---- the host interface ---- */

static int ft_tx_sg(struct ath10k *ar, u8 pipe, struct ath10k_hif_sg_item *items,
		    int n)
{
	/* one HTC frame, scattered (an HTT data frame: the header and
	 * descriptor, then the frame's first bytes) */
	u32 total = 0, at = 0;
	struct fw_msg *msg;

	for (int i = 0; i < n; i++)
		total += items[i].len;
	msg = kzalloc(sizeof(*msg) + total, GFP_ATOMIC);
	T_ASSERT(msg);
	msg->skb = items[0].transfer_context;
	msg->pipe = pipe;
	msg->len = total;
	for (int i = 0; i < n; i++) {
		memcpy(msg->data + at, items[i].vaddr, items[i].len);
		at += items[i].len;
	}
	spin_lock_bh(&g_fw.lock);
	list_add_tail(&msg->list, &g_fw.queue);
	spin_unlock_bh(&g_fw.lock);
	queue_work(g_fw.wq, &g_fw.work);
	return 0;
}

static int ft_diag_read(struct ath10k *ar, u32 address, void *buf,
			size_t len)
{
	for (size_t i = 0; i < len; i += 4) {
		u32 v = mem_read(address + (u32)i);

		memcpy((u8 *)buf + i, &v, min_t(size_t, 4, len - i));
	}
	return 0;
}

static int ft_diag_write(struct ath10k *ar, u32 address, const void *data,
			 int nbytes)
{
	return 0;
}

static int ft_start(struct ath10k *ar)
{
	g_fw.started = true;
	g_fw.next_eid = 1;
	g_fw.eid_wmi = g_fw.eid_htt = 0;
	memset(g_fw.svc, 0, sizeof(g_fw.svc));
	g_fw.n_boots++;
	/* the target's first message after start */
	if (!g_fw.mute)
		fw_ready();
	return 0;
}

static void ft_stop(struct ath10k *ar)
{
	struct fw_msg *msg, *tmp;
	LIST_HEAD(left);

	fw_flush();
	g_fw.started = false;
	/* sends the device did not take complete as the copy engine
	 * cleanup does */
	spin_lock_bh(&g_fw.lock);
	list_splice_init(&g_fw.queue, &left);
	spin_unlock_bh(&g_fw.lock);
	list_for_each_entry_safe(msg, tmp, &left, list) {
		local_bh_disable();
		ath10k_htc_tx_completion_handler(ar, msg->skb);
		local_bh_enable();
		kfree(msg);
	}
}

static int ft_map_service_to_pipe(struct ath10k *ar, u16 service_id,
				  u8 *ul_pipe, u8 *dl_pipe)
{
	switch (service_id) {
	case ATH10K_HTC_SVC_ID_RSVD_CTRL:
		*ul_pipe = 0;
		*dl_pipe = 1;
		return 0;
	case ATH10K_HTC_SVC_ID_WMI_CONTROL:
		*ul_pipe = 3;
		*dl_pipe = 2;
		return 0;
	case ATH10K_HTC_SVC_ID_HTT_DATA_MSG:
		*ul_pipe = 4;
		*dl_pipe = 1;
		return 0;
	default:
		return -ENOENT;
	}
}

static void ft_get_default_pipe(struct ath10k *ar, u8 *ul_pipe, u8 *dl_pipe)
{
	*ul_pipe = 0;
	*dl_pipe = 1;
}

static void ft_send_complete_check(struct ath10k *ar, u8 pipe, int force)
{
}

static u16 ft_free_queue(struct ath10k *ar, u8 pipe)
{
	return 64;
}

static u32 ft_read32(struct ath10k *ar, u32 address)
{
	return mem_read(address);
}

static void ft_write32(struct ath10k *ar, u32 address, u32 value)
{
	mem_write(address, value);
}

static int ft_power_up(struct ath10k *ar, enum ath10k_firmware_mode mode)
{
	return 0;
}

static void ft_power_down(struct ath10k *ar)
{
}

static const struct ath10k_hif_ops g_ft_hif = {
	.tx_sg = ft_tx_sg,
	.diag_read = ft_diag_read,
	.diag_write = ft_diag_write,
	.exchange_bmi_msg = ft_bmi,
	.start = ft_start,
	.stop = ft_stop,
	.map_service_to_pipe = ft_map_service_to_pipe,
	.get_default_pipe = ft_get_default_pipe,
	.send_complete_check = ft_send_complete_check,
	.get_free_queue_number = ft_free_queue,
	.read32 = ft_read32,
	.write32 = ft_write32,
	.power_up = ft_power_up,
	.power_down = ft_power_down,
};

/* ===========================================================================
 * Firmware and board files
 * ======================================================================== */

/* A core instance for the parsers (no device behind it). */
static struct ath10k *parse_ar(void)
{
	static struct ath10k *ar;
	static struct device dev;

	if (ar)
		return ar;
	device_initialize(&dev);
	dev_set_name(&dev, "ath10kparse");
	dev.coherent_dma_mask = DMA_BIT_MASK(32);
	ar = ath10k_core_create(0, &dev, ATH10K_BUS_PCI, ATH10K_HW_QCA6174,
				&g_ft_hif);
	T_ASSERT(ar);
	return ar;
}

static bool inside(const void *p, size_t len, const u8 *base, size_t size)
{
	return (const u8 *)p >= base && len <= size &&
	       (const u8 *)p - base <= (ptrdiff_t)(size - len);
}

/* firmware-N.bin through the driver's element parser; the code swap
 * segment through its parser.  0 or the parser's error. */
static int parse_fw(const char *dir, const char *name, const u8 *img,
		    size_t len, bool check)
{
	struct ath10k *ar = parse_ar();
	struct ath10k_fw_file *f = &ar->normal_mode_fw.fw_file;
	char full[200];
	int ret;

	snprintf(full, sizeof(full), "%s/%s", dir, name);
	atht_fw_set(full, img, len);
	ar->hw_params.fw.dir = dir;
	memset(f, 0, sizeof(*f));
	ret = ath10k_core_fetch_firmware_api_n(ar, name, f);
	if (!ret) {
		const u8 *base = f->firmware->data;
		size_t size = f->firmware->size;

		if (f->firmware_data)
			T_ASSERT(inside(f->firmware_data, f->firmware_len,
					base, size));
		if (f->otp_data)
			T_ASSERT(inside(f->otp_data, f->otp_len, base, size));
		if (f->codeswap_data) {
			T_ASSERT(inside(f->codeswap_data, f->codeswap_len,
					base, size));
			if (!ath10k_swap_code_seg_init(ar, f))
				ath10k_swap_code_seg_release(ar, f);
		}
		if (check)
			T_ASSERT(f->wmi_op_version > ATH10K_FW_WMI_OP_VERSION_UNSET &&
				 f->wmi_op_version < ATH10K_FW_WMI_OP_VERSION_MAX);
		ath10k_core_free_firmware_files(ar);
	}
	atht_fw_set(full, NULL, 0);
	return ret;
}

/* The board names of a board-2.bin (own walk, length-checked). */
static int board_names(const u8 *d, size_t len, char names[][128], int max)
{
	size_t magic = ALIGN(strlen(ATH10K_BOARD_MAGIC) + 1, 4), off = magic;
	int n = 0;

	if (len < magic || memcmp(d, ATH10K_BOARD_MAGIC,
				  strlen(ATH10K_BOARD_MAGIC) + 1))
		return -1;
	while (off + 8 <= len) {
		u32 id = get_unaligned_le32(d + off);
		u32 ilen = get_unaligned_le32(d + off + 4);
		size_t sub = off + 8, end;

		if (ilen > len - off - 8)
			return -1;
		end = sub + ilen;
		if (id == ATH10K_BD_IE_BOARD) {
			while (sub + 8 <= end) {
				u32 sid = get_unaligned_le32(d + sub);
				u32 slen = get_unaligned_le32(d + sub + 4);

				if (slen > end - sub - 8)
					break;
				if (sid == ATH10K_BD_IE_BOARD_NAME && n < max &&
				    slen < 128) {
					memcpy(names[n], d + sub + 8, slen);
					names[n][slen] = 0;
					n++;
				}
				sub += 8 + ALIGN(slen, 4);
			}
		}
		off = end;
		off = ALIGN(off, 4);
	}
	return n;
}

static int parse_board(const char *dir, const u8 *img, size_t len,
		       const char *boardname)
{
	struct ath10k *ar = parse_ar();
	char full[200];
	int ret;

	snprintf(full, sizeof(full), "%s/%s", dir, ATH10K_BOARD_API2_FILE);
	atht_fw_set(full, img, len);
	ar->hw_params.fw.dir = dir;
	ar->normal_mode_fw.board = NULL;
	ret = ath10k_core_fetch_board_data_api_n(ar, boardname, NULL, NULL,
						 ATH10K_BOARD_API2_FILE);
	if (!ret) {
		const u8 *base = ar->normal_mode_fw.board->data;
		size_t size = ar->normal_mode_fw.board->size;

		T_ASSERT(inside(ar->normal_mode_fw.board_data,
				ar->normal_mode_fw.board_len, base, size));
		ath10k_core_free_board_files(ar);
	}
	atht_fw_set(full, NULL, 0);
	return ret;
}

static const char *const g_dirs[] = {
	QCA988X_HW_2_0_FW_DIR, QCA9887_HW_1_0_FW_DIR, QCA6174_HW_2_1_FW_DIR,
	QCA6174_HW_3_0_FW_DIR, QCA99X0_HW_2_0_FW_DIR, QCA9984_HW_1_0_FW_DIR,
	QCA9888_HW_2_0_FW_DIR, QCA9377_HW_1_0_FW_DIR, QCA4019_HW_1_0_FW_DIR,
	WCN3990_HW_1_0_FW_DIR,
};

void ath10kt_fw_real(void)
{
	static char names[512][128];
	int nfw = 0, nboard = 0, nbn = 0;

	for (size_t d = 0; d < ARRAY_SIZE(g_dirs); d++) {
		char **files;
		int n = atht_fw_list(g_dirs[d], "", &files);

		for (int i = 0; i < n; i++) {
			const char *base = strrchr(files[i], '/') + 1;
			unsigned long len;
			u8 *img;

			if (strncmp(base, "firmware", 8) &&
			    strcmp(base, ATH10K_BOARD_API2_FILE))
				continue;
			img = atht_fw_read(files[i], &len);
			T_ASSERT(img);
			if (!strncmp(base, "firmware", 8)) {
				struct ath10k *ar = parse_ar();

				T_EQ(parse_fw(g_dirs[d], base, img, len, true),
				     0);
				kprintf("ath10k: %s: %lu bytes, WMI op %d, HTT op %d\n",
					files[i], len,
					ar->normal_mode_fw.fw_file.wmi_op_version,
					ar->normal_mode_fw.fw_file.htt_op_version);
				nfw++;
			} else {
				int nb = board_names(img, len, names, 512);

				T_ASSERT(nb > 0);
				/* every board name is found with its data */
				for (int b = 0; b < nb; b++)
					T_EQ(parse_board(g_dirs[d], img, len,
							 names[b]), 0);
				T_EQ(parse_board(g_dirs[d], img, len,
						 "bus=pci,no-such-board"),
				     -ENODATA);
				nboard++;
				nbn += nb;
			}
			atht_fw_free(img);
		}
		atht_fw_list_free(files, n);
	}
	T_ASSERT(nfw >= 10 && nboard >= 6);
	kprintf("ath10k: %d firmware files parsed, %d board-2.bin files with %d board names all found\n",
		nfw, nboard, nbn);
}

static void mutate(u8 *b, size_t len)
{
	int n = 1 + atht_rand() % 8;

	for (int i = 0; i < n && len; i++) {
		size_t at = atht_rand() % len;

		switch (atht_rand() % 4) {
		case 0:
			b[at] ^= (u8)(1 << (atht_rand() % 8));
			break;
		case 1:
			b[at] = (u8)atht_rand();
			break;
		case 2: /* an element length */
			if (at + 4 <= len)
				put_unaligned_le32(atht_rand() % 0x2000, b + at);
			break;
		default:
			if (at + 4 <= len)
				put_unaligned_le32(atht_rand(), b + at);
			break;
		}
	}
}

/* A real image with every element cut to at most 64 bytes (lengths
 * adjusted, padding kept): the element structure of the file in a size
 * the fuzzer can mutate thoroughly. */
static size_t compact_fw(const u8 *img, size_t len, u8 *out, size_t cap)
{
	size_t magic = ALIGN(strlen(ATH10K_FIRMWARE_MAGIC) + 1, 4);
	size_t off = magic, o = magic;

	T_ASSERT(len >= magic && cap >= magic);
	memcpy(out, img, magic);
	while (off + 8 <= len) {
		u32 id = get_unaligned_le32(img + off);
		u32 ilen = get_unaligned_le32(img + off + 4);
		u32 keep = min_t(u32, ilen, 64);

		if (ilen > len - off - 8 || o + 8 + ALIGN(keep, 4) > cap)
			break;
		put_unaligned_le32(id, out + o);
		put_unaligned_le32(keep, out + o + 4);
		memcpy(out + o + 8, img + off + 8, keep);
		memset(out + o + 8 + keep, 0, ALIGN(keep, 4) - keep);
		o += 8 + ALIGN(keep, 4);
		off += 8 + ALIGN(ilen, 4);
	}
	return o;
}

void ath10kt_fw_fuzz(void)
{
	int iters = atht_iters(50000), ok = 0, w0 = g_test_warnings;
	static const char *const seeds[] = {
		QCA6174_HW_3_0_FW_DIR "/firmware-6.bin",
		QCA988X_HW_2_0_FW_DIR "/firmware-5.bin",
		QCA9377_HW_1_0_FW_DIR "/firmware-6.bin",
		QCA99X0_HW_2_0_FW_DIR "/firmware-5.bin",
	};
	static const char *const bseeds[] = {
		QCA6174_HW_3_0_FW_DIR "/board-2.bin",
		QCA9984_HW_1_0_FW_DIR "/board-2.bin",
	};
	static char names[ARRAY_SIZE(bseeds)][512][128];
	u8 *simg[ARRAY_SIZE(seeds)], *bimg[ARRAY_SIZE(bseeds)];
	unsigned long slen[ARRAY_SIZE(seeds)], blens[ARRAY_SIZE(bseeds)];
	int bn[ARRAY_SIZE(bseeds)];

	/* the seeds, read once */
	for (size_t k = 0; k < ARRAY_SIZE(seeds); k++) {
		simg[k] = atht_fw_read(seeds[k], &slen[k]);
		T_ASSERT(simg[k]);
	}
	for (size_t k = 0; k < ARRAY_SIZE(bseeds); k++) {
		size_t off = ALIGN(strlen(ATH10K_BOARD_MAGIC) + 1, 4);

		bimg[k] = atht_fw_read(bseeds[k], &blens[k]);
		T_ASSERT(bimg[k]);
		/* the first four boards of the file (whole elements): the
		 * parser walks the same structure, at a size the fuzzer can
		 * run often */
		for (int e = 0; e < 4 && off + 8 <= blens[k]; e++)
			off += 8 + ALIGN(get_unaligned_le32(bimg[k] + off + 4), 4);
		if (off < blens[k])
			blens[k] = off;
		bn[k] = board_names(bimg[k], blens[k], names[k], 512);
		T_ASSERT(bn[k] > 0);
	}
	for (int i = 0; i < iters; i++) {
		size_t k = i % ARRAY_SIZE(seeds);
		unsigned long len = slen[k];
		u8 *img = simg[k], *b;
		size_t blen;

		/* the compacted image (all elements, short), mutated;
		 * sometimes cut anywhere */
		b = kmalloc(2048, GFP_KERNEL);
		T_ASSERT(b);
		blen = compact_fw(img, len, b, 2048);
		if (atht_rand() % 4 == 0)
			blen = atht_rand() % (blen + 1);
		if (blen >= 16 && atht_rand() % 8 == 0) {
			/* a synthetic code swap element at the end */
			put_unaligned_le32(ATH10K_FW_IE_FW_CODE_SWAP_IMAGE,
					   b + blen - 16);
			put_unaligned_le32(8, b + blen - 12);
		}
		mutate(b, blen);
		if (!parse_fw("ath10k/FUZZ", "firmware-6.bin", b, blen, false))
			ok++;
		kfree(b);
	}
	kprintf("ath10k: firmware element fuzz: %d images, %d accepted, %d warnings\n",
		iters, ok, g_test_warnings - w0);
	ok = 0;
	for (int i = 0; i < iters; i++) {
		size_t k = i % ARRAY_SIZE(bseeds);
		unsigned long len = blens[k];
		u8 *img = bimg[k], *b;

		b = kmalloc(len, GFP_KERNEL);
		T_ASSERT(b);
		memcpy(b, img, len);
		mutate(b, len);
		if (atht_rand() % 4 == 0)
			len = atht_rand() % (len + 1);
		if (!parse_board("ath10k/FUZZ", b, len,
				 names[k][atht_rand() % bn[k]]))
			ok++;
		kfree(b);
	}
	for (size_t k = 0; k < ARRAY_SIZE(seeds); k++)
		atht_fw_free(simg[k]);
	for (size_t k = 0; k < ARRAY_SIZE(bseeds); k++)
		atht_fw_free(bimg[k]);
	/* code swap segments alone: random item lists */
	for (int i = 0; i < iters / 10; i++) {
		struct ath10k *ar = parse_ar();
		struct ath10k_fw_file f = {};
		size_t len = 16 + atht_rand() % 256;
		u8 *b = kmalloc(len, GFP_KERNEL);

		T_ASSERT(b);
		atht_fill(b, (unsigned int)len);
		for (size_t o = 0; o + 8 <= len; o += 8 + (atht_rand() % 32))
			put_unaligned_le32(atht_rand() % 48, b + o + 4);
		f.codeswap_data = b;
		f.codeswap_len = len;
		if (!ath10k_swap_code_seg_init(ar, &f))
			ath10k_swap_code_seg_release(ar, &f);
		kfree(b);
	}
	kprintf("ath10k: board-2.bin fuzz: %d images, %d found; %d code swap lists; %d warnings\n",
		iters, ok, iters / 10, g_test_warnings - w0);
	g_test_warnings = w0;
}

/* ===========================================================================
 * The device over the fake firmware
 * ======================================================================== */

static struct ath10k *g_ar;
static struct device g_dev;
static struct net_device *g_nd;

/* Wait (ticking the fake clock) until cond() or `ms' passed. */
static bool wait_for(bool (*cond)(void), int ms)
{
	for (int t = 0; t < ms; t += 2) {
		if (cond())
			return true;
		msleep(2);
		wl_host_tick(2);
	}
	return cond();
}

static bool registered(void)
{
	return test_bit(ATH10K_FLAG_CORE_REGISTERED, &g_ar->dev_flags);
}

static bool state_on(void)
{
	bool on;

	mutex_lock(&g_ar->conf_mutex);
	on = g_ar->state == ATH10K_STATE_ON;
	mutex_unlock(&g_ar->conf_mutex);
	return on;
}

static bool scan_idle(void)
{
	bool idle;

	spin_lock_bh(&g_ar->data_lock);
	idle = g_ar->scan.state == ATH10K_SCAN_IDLE;
	spin_unlock_bh(&g_ar->data_lock);
	return idle;
}

static bool scan_running(void)
{
	bool r;

	spin_lock_bh(&g_ar->data_lock);
	r = g_ar->scan.state == ATH10K_SCAN_RUNNING;
	spin_unlock_bh(&g_ar->data_lock);
	return r;
}

/* The board name the driver builds from the PCI ids is one of the real
 * board-2.bin's: take the subsystem ids of its first PCI QCA6174 name. */
static void pick_subsystem(struct ath10k *ar)
{
	static char names[512][128];
	unsigned long len;
	u8 *img = atht_fw_read(QCA6174_HW_3_0_FW_DIR "/board-2.bin", &len);
	int nb;

	T_ASSERT(img);
	nb = board_names(img, len, names, 512);
	for (int i = 0; i < nb; i++) {
		unsigned int sv, sd;

		if (sscanf(names[i],
			   "bus=pci,vendor=168c,device=003e,subsystem-vendor=%x,subsystem-device=%x",
			   &sv, &sd) == 2 && !strstr(names[i], "variant")) {
			ar->id.subsystem_vendor = (u16)sv;
			ar->id.subsystem_device = (u16)sd;
			break;
		}
	}
	atht_fw_free(img);
	T_ASSERT(ar->id.subsystem_vendor);
}

/* An SMBIOS board data variant structure (type 0xf8) as some laptops
 * carry: the driver reads and validates it (ath10k_core_check_bdfext). */
static u8 g_bdfext[64];
static const void *g_dmi[2];

static void set_bdfext(const char *variant)
{
	const char *magic = ATH10K_SMBIOS_BDF_EXT_MAGIC;
	size_t ml = strlen(magic);

	memset(g_bdfext, 0, sizeof(g_bdfext));
	g_bdfext[0] = ATH10K_SMBIOS_BDF_EXT_TYPE;
	g_bdfext[1] = ATH10K_SMBIOS_BDF_EXT_LENGTH;
	g_bdfext[ATH10K_SMBIOS_BDF_EXT_OFFSET] = 1;
	memcpy(g_bdfext + ATH10K_SMBIOS_BDF_EXT_LENGTH, magic, ml);
	memcpy(g_bdfext + ATH10K_SMBIOS_BDF_EXT_LENGTH + ml, variant,
	       strlen(variant));
	g_dmi[0] = g_bdfext;
	g_dmi[1] = NULL;
	atht_dmi_structs = g_dmi;
}

static void need_dev(void)
{
	struct ath10k_bus_params bus = {
		.dev_type = ATH10K_DEV_TYPE_LL,
		.chip_id = QCA6174_HW_3_2_CHIP_ID_REV,
	};
	struct ath10k *ar;

	if (g_ar)
		return;
	spin_lock_init(&g_fw.lock);
	INIT_LIST_HEAD(&g_fw.queue);
	mutex_init(&g_fw.rx_mtx);
	g_fw.wq = alloc_ordered_workqueue("ath10kfw", 0);
	T_ASSERT(g_fw.wq);
	INIT_WORK(&g_fw.work, fw_work);
	device_initialize(&g_dev);
	dev_set_name(&g_dev, "0000:03:00.0");
	g_dev.coherent_dma_mask = DMA_BIT_MASK(32);
	ar = ath10k_core_create(0, &g_dev, ATH10K_BUS_PCI, ATH10K_HW_QCA6174,
				&g_ft_hif);
	T_ASSERT(ar);
	g_fw.ar = g_ar = ar;
	ar->dev_id = QCA6174_2_1_DEVICE_ID;
	ar->id.vendor = PCI_VENDOR_ID_ATHEROS;
	ar->id.device = QCA6174_2_1_DEVICE_ID;
	pick_subsystem(ar);
	T_EQ(atht_fw_set_file(QCA6174_HW_3_0_FW_DIR "/firmware-6.bin"), 0);
	T_EQ(atht_fw_set_file(QCA6174_HW_3_0_FW_DIR "/board-2.bin"), 0);
	T_EQ(atht_fw_set_file(QCA6174_HW_3_0_FW_DIR "/board.bin"), 0);
	/* a variant name the board file does not have: the driver falls
	 * back to the name without it */
	set_bdfext("LikeOSTest");
	T_EQ(ath10k_core_register(ar, &bus), 0);
	T_ASSERT(wait_for(registered, 30000));
	T_ASSERT(!strcmp(ar->id.bdf_ext, "LikeOSTest"));
	g_nd = atht_first_netdev(ar->hw);
	T_ASSERT(g_nd);
}

void ath10kt_boot(void)
{
	struct wiphy *wiphy;

	need_dev();
	wiphy = g_ar->hw->wiphy;
	T_EQ(g_fw.n_boots, 1);
	T_EQ(g_fw.n_init, 1);
	T_EQ(g_fw.n_htt_ver, 1);
	T_EQ(g_fw.n_suspend, 1); /* the probe boots, then stops the firmware */
	T_ASSERT(g_fw.n_echo >= 1); /* the receive filter reset barrier */
	T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]);
	T_ASSERT(wiphy->bands[NL80211_BAND_5GHZ]);
	T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]->ht_cap.ht_supported);
	T_ASSERT(wiphy->bands[NL80211_BAND_5GHZ]->vht_cap.vht_supported);
	T_ASSERT(ether_addr_equal(g_nd->dev_addr, g_mac));
	kprintf("ath10k: %s registered: firmware %s, board %04x:%04x, bands 2.4+5 GHz (HT, VHT), %s\n",
		g_ar->hw_params.name, wiphy->fw_version,
		g_ar->id.subsystem_vendor, g_ar->id.subsystem_device,
		g_nd->name);
}

static void scan_once(int beacons)
{
	unsigned int freqs[1] = { 2437 };
	u8 frame[128];
	int flen = beacon(frame), starts = g_fw.n_scan_start;

	atht_nl_open();
	T_EQ(atht_nl_scan(g_nd->ifindex, freqs, 1), 0);
	T_EQ(g_fw.n_scan_start, starts + 1);
	T_ASSERT(wait_for(scan_running, 3000));
	for (int i = 0; i < beacons; i++)
		fw_mgmt_rx(frame, (u32)flen, 6);
	fw_scan_event(WMI_SCAN_EVENT_COMPLETED, WMI_SCAN_REASON_COMPLETED, 0);
	T_EQ(atht_nl_wait_scan_done(5000), 0);
	T_ASSERT(wait_for(scan_idle, 3000));
	T_EQ(atht_nl_count_bss(g_nd->ifindex, g_ap), beacons ? 1 : 0);
}

static int g_want_boots;

static bool booted_again(void)
{
	return g_fw.n_boots >= g_want_boots && state_on();
}

void ath10kt_glue(void)
{
	int boots;

	need_dev();
	/* the interface up boots the firmware again */
	rtnl_lock();
	T_EQ(dev_change_flags(g_nd, g_nd->flags | IFF_UP), 0);
	rtnl_unlock();
	T_ASSERT(state_on());
	T_EQ(g_fw.n_boots, 2);
	T_ASSERT(g_fw.n_vdev_create >= 2);
	/* a scan from user space reaches the firmware, a beacon comes in
	 * on the management path, the scan completes */
	scan_once(1);
	kprintf("ath10k: scan: start command, beacon, completion -> NEW_SCAN_RESULTS with the BSS\n");
	/* a firmware crash: recovery restarts the device through net80211
	 * (all state re-sent), the interface stays up and scans again */
	boots = g_fw.n_boots;
	g_want_boots = boots + 1;
	ath10k_core_start_recovery(g_ar);
	T_ASSERT(wait_for(booted_again, 30000));
	T_EQ(g_fw.n_boots, boots + 1);
	T_ASSERT(netif_running(g_nd));
	scan_once(1);
	kprintf("ath10k: firmware restart: booted again, interface up, scan works\n");
}

static void fw_rfkill(bool on)
{
	struct msgb m;
	struct wmi_tlv_rfkill_state_change_ev ev = {
		.radio_state = __cpu_to_le32(on ? WMI_TLV_RFKILL_RADIO_STATE_ON :
						  0),
	};

	mb_wmi(&m, WMI_TLV_RFKILL_STATE_CHANGE_EVENTID);
	mb_tlv(&m, WMI_TLV_TAG_STRUCT_RFKILL_EVENT, &ev, sizeof(ev));
	mb_send(&m);
}

/* ---- hostile messages ---- */

static const u32 g_events[] = {
	WMI_TLV_MGMT_RX_EVENTID, WMI_TLV_SCAN_EVENTID, WMI_TLV_CHAN_INFO_EVENTID,
	WMI_TLV_ECHO_EVENTID, WMI_TLV_DEBUG_MESG_EVENTID,
	WMI_TLV_UPDATE_STATS_EVENTID, WMI_TLV_PEER_STATS_INFO_EVENTID,
	WMI_TLV_VDEV_START_RESP_EVENTID, WMI_TLV_VDEV_STOPPED_EVENTID,
	WMI_TLV_VDEV_DELETE_RESP_EVENTID, WMI_TLV_PEER_STA_KICKOUT_EVENTID,
	WMI_TLV_HOST_SWBA_EVENTID, WMI_TLV_TBTTOFFSET_UPDATE_EVENTID,
	WMI_TLV_PHYERR_EVENTID, WMI_TLV_ROAM_EVENTID, WMI_TLV_PROFILE_MATCH,
	WMI_TLV_DEBUG_PRINT_EVENTID, WMI_TLV_PDEV_QVIT_EVENTID,
	WMI_TLV_WLAN_PROFILE_DATA_EVENTID, WMI_TLV_RTT_MEASUREMENT_REPORT_EVENTID,
	WMI_TLV_TSF_MEASUREMENT_REPORT_EVENTID, WMI_TLV_RTT_ERROR_REPORT_EVENTID,
	WMI_TLV_WOW_WAKEUP_HOST_EVENTID, WMI_TLV_DCS_INTERFERENCE_EVENTID,
	WMI_TLV_PDEV_TPC_CONFIG_EVENTID, WMI_TLV_PDEV_FTM_INTG_EVENTID,
	WMI_TLV_GTK_OFFLOAD_STATUS_EVENTID, WMI_TLV_GTK_REKEY_FAIL_EVENTID,
	WMI_TLV_TX_DELBA_COMPLETE_EVENTID, WMI_TLV_TX_ADDBA_COMPLETE_EVENTID,
	WMI_TLV_VDEV_INSTALL_KEY_COMPLETE_EVENTID, WMI_TLV_SERVICE_READY_EVENTID,
	WMI_TLV_READY_EVENTID, WMI_TLV_SERVICE_AVAILABLE_EVENTID,
	WMI_TLV_OFFLOAD_BCN_TX_STATUS_EVENTID,
	WMI_TLV_DIAG_DATA_CONTAINER_EVENTID, WMI_TLV_DIAG_EVENTID,
	WMI_TLV_P2P_NOA_EVENTID, WMI_TLV_TX_PAUSE_EVENTID,
	WMI_TLV_RFKILL_STATE_CHANGE_EVENTID, WMI_TLV_PDEV_TEMPERATURE_EVENTID,
	WMI_TLV_TDLS_PEER_EVENTID, WMI_TLV_PEER_DELETE_RESP_EVENTID,
	WMI_TLV_MGMT_TX_COMPLETION_EVENTID,
	WMI_TLV_MGMT_TX_BUNDLE_COMPLETION_EVENTID,
};

static const u16 g_tags[] = {
	WMI_TLV_TAG_ARRAY_BYTE, WMI_TLV_TAG_ARRAY_UINT32,
	WMI_TLV_TAG_ARRAY_STRUCT, WMI_TLV_TAG_STRUCT_CHAN_INFO_EVENT,
	WMI_TLV_TAG_STRUCT_COMB_PHYERR_RX_HDR,
	WMI_TLV_TAG_STRUCT_DIAG_DATA_CONTAINER_EVENT,
	WMI_TLV_TAG_STRUCT_ECHO_EVENT, WMI_TLV_TAG_STRUCT_HAL_REG_CAPABILITIES,
	WMI_TLV_TAG_STRUCT_HOST_SWBA_EVENT, WMI_TLV_TAG_STRUCT_MGMT_RX_HDR,
	WMI_TLV_TAG_STRUCT_MGMT_TX_COMPL_EVENT,
	WMI_TLV_TAG_STRUCT_OFFLOAD_BCN_TX_STATUS_EVENT,
	WMI_TLV_TAG_STRUCT_P2P_NOA_EVENT, WMI_TLV_TAG_STRUCT_P2P_NOA_INFO,
	WMI_TLV_TAG_STRUCT_PEER_STA_KICKOUT_EVENT,
	WMI_TLV_TAG_STRUCT_PEER_STATS_INFO_EVENT,
	WMI_TLV_TAG_STRUCT_READY_EVENT, WMI_TLV_TAG_STRUCT_RFKILL_EVENT,
	WMI_TLV_TAG_STRUCT_ROAM_EVENT, WMI_TLV_TAG_STRUCT_SCAN_EVENT,
	WMI_TLV_TAG_STRUCT_SERVICE_AVAILABLE_EVENT,
	WMI_TLV_TAG_STRUCT_SERVICE_READY_EVENT, WMI_TLV_TAG_STRUCT_STATS_EVENT,
	WMI_TLV_TAG_STRUCT_TDLS_PEER_EVENT, WMI_TLV_TAG_STRUCT_TIM_INFO,
	WMI_TLV_TAG_STRUCT_TX_PAUSE_EVENT,
	WMI_TLV_TAG_STRUCT_VDEV_START_RESPONSE_EVENT,
	WMI_TLV_TAG_STRUCT_WLAN_HOST_MEM_REQ, WMI_TLV_TAG_STRUCT_WOW_EVENT_INFO,
};

/* One buffer into the receive path, with the bytes behind it poisoned
 * (a parser reading past the device's length is reported). */
static void rx_hostile(const u8 *data, u32 len)
{
	struct sk_buff *skb = dev_alloc_skb(len + 8);
	u8 *tail;
	unsigned int room;

	T_ASSERT(skb);
	skb_put_data(skb, data, len);
	tail = skb_tail_pointer(skb);
	room = skb_tailroom(skb);
	atht_poison(tail, room);
	/* our own hold on the buffer keeps it from being reused (by another
	 * thread) while it is poisoned */
	skb_get(skb);
	mutex_lock(&g_fw.rx_mtx);
	local_bh_disable();
	ath10k_htc_rx_completion_handler(g_ar, skb);
	local_bh_enable();
	mutex_unlock(&g_fw.rx_mtx);
	atht_unpoison(tail, room);
	kfree_skb(skb);
}

static u32 hostile_wmi(struct msgb *m)
{
	int ntlv = atht_rand() % 4;

	mb_wmi(m, g_events[atht_rand() % ARRAY_SIZE(g_events)]);
	for (int i = 0; i < ntlv; i++) {
		u8 body[256];
		u16 len = (u16)(atht_rand() % 4 ? atht_rand() % 96 :
				atht_rand() % sizeof(body));

		atht_fill(body, len);
		/* sane small counts in half of the cases */
		if (len >= 8 && atht_rand() % 2)
			for (u16 o = 0; o + 4 <= len; o += 4)
				put_unaligned_le32(atht_rand() % 8, body + o);
		mb_tlv(m, g_tags[atht_rand() % ARRAY_SIZE(g_tags)], body, len);
	}
	/* a lying TLV length at the end */
	if (atht_rand() % 4 == 0 && m->len >= 12)
		put_unaligned_le16(atht_rand(), m->buf + m->len - 4);
	return m->len;
}

static u32 hostile_htt(struct msgb *m)
{
	u8 body[512];
	u32 len = atht_rand() % 4 ? atht_rand() % 64 : atht_rand() % 512;

	mb_start(m, g_fw.eid_htt);
	atht_fill(body, len);
	if (len)
		body[0] = (u8)(atht_rand() % (HTT_TLV_T2H_MSG_TYPE_TEST + 2));
	for (u32 o = 4; o + 4 <= len && atht_rand() % 2; o += 4)
		put_unaligned_le32(atht_rand() % 16, body + o);
	mb_put(m, body, len);
	return m->len;
}

void ath10kt_msgfuzz(void)
{
	int iters = atht_iters(100000), w0;
	int kinds[5] = {};

	need_dev();
	if (!netif_running(g_nd))
		ath10kt_glue();
	w0 = g_test_warnings;
	for (int i = 0; i < iters; i++) {
		struct msgb m;
		struct ath10k_htc_hdr *h = (void *)m.buf;
		int kind = atht_rand() % 5;
		u32 len;

		switch (kind) {
		case 0: /* anything */
			len = atht_rand() % 200;
			atht_fill(m.buf, len);
			break;
		case 1:
		case 2:
			len = hostile_wmi(&m);
			break;
		case 3:
			len = hostile_htt(&m);
			break;
		default: /* control endpoint, trailers */
			mb_start(&m, ATH10K_HTC_EP_0);
			len = atht_rand() % 32;
			atht_fill(m.buf + m.len, len);
			m.len += len;
			len = m.len;
			h->flags = (u8)atht_rand();
			h->trailer_len = (u8)(atht_rand() % 40);
			break;
		}
		kinds[kind]++;
		if (kind) {
			h->len = __cpu_to_le16(len - sizeof(*h));
			if (atht_rand() % 8 == 0)
				h->len = (__le16)atht_rand();
			if (kind != 4 && atht_rand() % 8 == 0) {
				h->flags |= ATH10K_HTC_FLAG_TRAILER_PRESENT;
				h->trailer_len = (u8)atht_rand();
			}
		}
		rx_hostile(m.buf, len);
		/* the work the events queued runs */
		if (i % 64 == 0) {
			fw_flush();
			flush_workqueue(g_ar->workqueue);
		}
	}
	fw_flush();
	flush_workqueue(g_ar->workqueue);
	kprintf("ath10k: hostile messages: %d (%d raw, %d WMI, %d HTT, %d control), %d warnings\n",
		iters, kinds[0], kinds[1] + kinds[2], kinds[3], kinds[4],
		g_test_warnings - w0);
	g_test_warnings = w0;
	/* the device still works: a hostile radio switch event may have
	 * switched the radio off -- the firmware reports it on again; the
	 * interface comes up again if it went down; then a scan */
	kprintf("ath10k: after the hostile messages: state %d, hw rfkill %d, interface %s\n",
		g_ar->state, g_ar->hw_rfkill_on,
		netif_running(g_nd) ? "up" : "down");
	fw_rfkill(true);
	fw_flush();
	flush_workqueue(g_ar->workqueue);
	if (!netif_running(g_nd)) {
		rtnl_lock();
		T_EQ(dev_change_flags(g_nd, g_nd->flags | IFF_UP), 0);
		rtnl_unlock();
	}
	T_ASSERT(wait_for(state_on, 30000));
	if (!scan_idle()) {
		fw_scan_event(WMI_SCAN_EVENT_COMPLETED,
			      WMI_SCAN_REASON_CANCELLED, 0);
		T_ASSERT(wait_for(scan_idle, 5000));
	}
	scan_once(1);
	kprintf("ath10k: still scans after the hostile messages\n");
}

/* ===========================================================================
 * A connection end to end (conn_sim.c) with the firmware's validation
 * ======================================================================== */

#include "conn_sim.h"

/* What the firmware requires: a vdev started once created, up only when
 * started with an AID, the BSSID and an associated peer of that BSSID,
 * and with sane WMM parameters of every AC by then; a peer on a created
 * vdev, associated with an AID and legacy rates; keys for a known peer;
 * a beacon interval or DTIM period parameter never 0.  It answers what
 * the driver waits for: the vdev start response, the vdev stopped event,
 * the peer map/unmap and the security indication of a key (HTT). */
enum { A_VCREATE = 1, A_VSTART, A_VUP, A_VDOWN, A_VSTOP, A_PCREATE,
       A_PASSOC, A_PDELETE, A_KEY, A_WMM, A_BI };

#define AFW_VDEVS 16
#define AFW_PEERS 32

static struct {
	bool on;
	int errors;
	struct {
		bool created, started, up;
		u32 type;
		struct wmi_wmm_params wmm[4];
		bool wmm_set;
	} vdev[AFW_VDEVS];
	struct {
		bool used, assoc;
		u32 vdev;
		u8 addr[ETH_ALEN];
	} peer[AFW_PEERS];
	struct {
		u8 kind;
		u32 a;
	} log[1024];
	int n;
} g_afw;

static void afw_err(const char *fmt, ...) __printf(1, 2);
static void afw_err(const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	g_afw.errors++;
}

static void afw_log(u8 kind, u32 a)
{
	if (g_afw.n < (int)ARRAY_SIZE(g_afw.log)) {
		g_afw.log[g_afw.n].kind = kind;
		g_afw.log[g_afw.n].a = a;
		g_afw.n++;
	}
}

static const char *afw_name(u8 k)
{
	static const char *const n[] = { "?", "VDEV_CREATE", "VDEV_START",
		"VDEV_UP", "VDEV_DOWN", "VDEV_STOP", "PEER_CREATE",
		"PEER_ASSOC", "PEER_DELETE", "INSTALL_KEY", "WMM_PARAMS",
		"VDEV_SET_PARAM(bi/dtim)" };

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void afw_dump(int from)
{
	for (int i = from; i < g_afw.n; i++)
		kprintf("    %3d %-24s %u\n", i, afw_name(g_afw.log[i].kind),
			g_afw.log[i].a);
}

static int afw_peer(u32 vdev, const u8 *addr)
{
	for (int i = 0; i < AFW_PEERS; i++)
		if (g_afw.peer[i].used && g_afw.peer[i].vdev == vdev &&
		    ether_addr_equal(g_afw.peer[i].addr, addr))
			return i;
	return -1;
}

static void afw_htt(u8 type, const void *body, u32 len)
{
	struct msgb m;

	mb_start(&m, g_fw.eid_htt);
	mb_put(&m, &type, 1);
	mb_put(&m, body, len);
	mb_send(&m);
}

static void afw_event(u32 id, u16 tag, const void *ev, u16 len)
{
	struct msgb m;

	mb_wmi(&m, id);
	mb_tlv(&m, tag, ev, len);
	mb_send(&m);
}

static bool wmm_ok(const struct wmi_wmm_params *w)
{
	u32 cmin = __le32_to_cpu(w->cwmin), cmax = __le32_to_cpu(w->cwmax);
	u32 aifs = __le32_to_cpu(w->aifs);

	return cmin && cmin <= cmax && !(cmin & (cmin + 1)) &&
	       !(cmax & (cmax + 1)) && aifs >= 1 && aifs <= 15;
}

static void afw_wmi(u32 id, const u8 *b, u32 len)
{
	/* the command's structure after its TLV header (length, tag) */
	const u8 *c = b + 4;
	u32 cl = len >= 4 ? get_unaligned_le16(b) : 0;
	u32 vdev = cl >= 4 ? get_unaligned_le32(c) : 0;

	if (!g_afw.on || len < 8 || cl + 4 > len)
		return;
	if (vdev >= AFW_VDEVS && id != WMI_TLV_PDEV_SET_WMM_PARAMS_CMDID)
		vdev = 0;
	switch (id) {
	case WMI_TLV_VDEV_CREATE_CMDID:
		g_afw.vdev[vdev].created = true;
		g_afw.vdev[vdev].type = get_unaligned_le32(c + 4);
		afw_log(A_VCREATE, vdev);
		break;
	case WMI_TLV_VDEV_DELETE_CMDID:
		if (g_afw.vdev[vdev].started)
			afw_err("vdev %u deleted while started", vdev);
		memset(&g_afw.vdev[vdev], 0, sizeof(g_afw.vdev[vdev]));
		break;
	case WMI_TLV_VDEV_START_REQUEST_CMDID:
	case WMI_TLV_VDEV_RESTART_REQUEST_CMDID: {
		struct wmi_vdev_start_response_event ev = {
			.vdev_id = __cpu_to_le32(vdev),
		};

		if (!g_afw.vdev[vdev].created)
			afw_err("start of vdev %u never created", vdev);
		if (id == WMI_TLV_VDEV_START_REQUEST_CMDID &&
		    g_afw.vdev[vdev].started)
			afw_err("vdev %u started twice", vdev);
		g_afw.vdev[vdev].started = true;
		afw_log(A_VSTART, vdev);
		afw_event(WMI_TLV_VDEV_START_RESP_EVENTID,
			  WMI_TLV_TAG_STRUCT_VDEV_START_RESPONSE_EVENT, &ev,
			  sizeof(ev));
		break;
	}
	case WMI_TLV_VDEV_STOP_CMDID: {
		struct wmi_vdev_stopped_event ev = {
			.vdev_id = __cpu_to_le32(vdev),
		};

		if (!g_afw.vdev[vdev].started)
			afw_err("stop of vdev %u not started", vdev);
		if (g_afw.vdev[vdev].up)
			afw_err("stop of vdev %u while up", vdev);
		g_afw.vdev[vdev].started = false;
		afw_log(A_VSTOP, vdev);
		afw_event(WMI_TLV_VDEV_STOPPED_EVENTID,
			  WMI_TLV_TAG_STRUCT_VDEV_STOPPED_EVENT, &ev, sizeof(ev));
		break;
	}
	case WMI_TLV_VDEV_UP_CMDID: {
		const struct wmi_vdev_up_cmd *u = (const void *)c;
		int pi;

		if (cl < sizeof(*u))
			break;
		if (!g_afw.vdev[vdev].started)
			afw_err("vdev %u up while not started", vdev);
		if (g_afw.vdev[vdev].type == WMI_VDEV_TYPE_STA) {
			if (!__le32_to_cpu(u->vdev_assoc_id))
				afw_err("station vdev %u up with AID 0", vdev);
			if (is_zero_ether_addr(u->vdev_bssid.addr))
				afw_err("station vdev %u up without BSSID", vdev);
			pi = afw_peer(vdev, u->vdev_bssid.addr);
			if (pi < 0 || !g_afw.peer[pi].assoc)
				afw_err("station vdev %u up without an associated peer of its BSSID",
					vdev);
			if (!g_afw.vdev[vdev].wmm_set)
				afw_err("station vdev %u up without WMM parameters",
					vdev);
			for (int a = 0; a < 4 && g_afw.vdev[vdev].wmm_set; a++)
				if (!wmm_ok(&g_afw.vdev[vdev].wmm[a]))
					afw_err("station vdev %u up with invalid WMM parameters of AC %d",
						vdev, a);
		}
		g_afw.vdev[vdev].up = true;
		afw_log(A_VUP, __le32_to_cpu(u->vdev_assoc_id));
		break;
	}
	case WMI_TLV_VDEV_DOWN_CMDID:
		g_afw.vdev[vdev].up = false;
		afw_log(A_VDOWN, vdev);
		break;
	case WMI_TLV_VDEV_SET_PARAM_CMDID: {
		u32 pid = get_unaligned_le32(c + 4), val = get_unaligned_le32(c + 8);

		if (pid == g_ar->wmi.vdev_param->beacon_interval ||
		    pid == g_ar->wmi.vdev_param->dtim_period) {
			if (!val)
				afw_err("vdev %u: %s 0", vdev,
					pid == g_ar->wmi.vdev_param->beacon_interval ?
						"beacon interval" : "DTIM period");
			afw_log(A_BI, val);
		}
		break;
	}
	case WMI_TLV_VDEV_SET_WMM_PARAMS_CMDID: {
		const struct wmi_tlv_vdev_set_wmm_cmd *w = (const void *)c;

		if (cl < sizeof(*w))
			break;
		for (int a = 0; a < 4; a++)
			g_afw.vdev[vdev].wmm[a] = w->vdev_wmm_params[a].params;
		g_afw.vdev[vdev].wmm_set = true;
		afw_log(A_WMM, vdev);
		break;
	}
	case WMI_TLV_PEER_CREATE_CMDID: {
		const struct wmi_tlv_peer_create_cmd *pc = (const void *)c;
		struct htt_rx_peer_map map = {};
		int i;

		if (!g_afw.vdev[vdev].created)
			afw_err("peer on vdev %u never created", vdev);
		if (afw_peer(vdev, pc->peer_addr.addr) >= 0)
			afw_err("peer %pM created twice", pc->peer_addr.addr);
		for (i = 0; i < AFW_PEERS && g_afw.peer[i].used; i++)
			;
		T_ASSERT(i < AFW_PEERS);
		g_afw.peer[i].used = true;
		g_afw.peer[i].assoc = false;
		g_afw.peer[i].vdev = vdev;
		memcpy(g_afw.peer[i].addr, pc->peer_addr.addr, ETH_ALEN);
		afw_log(A_PCREATE, (u32)i);
		map.vdev_id = (u8)vdev;
		map.peer_id = __cpu_to_le16((u16)(i + 1));
		memcpy(map.addr, pc->peer_addr.addr, ETH_ALEN);
		afw_htt(HTT_TLV_T2H_MSG_TYPE_PEER_MAP, &map, sizeof(map));
		break;
	}
	case WMI_TLV_PEER_DELETE_CMDID: {
		const struct wmi_peer_delete_cmd *pd = (const void *)c;
		struct htt_rx_peer_unmap um = {};
		int i = afw_peer(vdev, pd->peer_macaddr.addr);

		if (i < 0) {
			afw_err("delete of unknown peer %pM", pd->peer_macaddr.addr);
			break;
		}
		g_afw.peer[i].used = false;
		afw_log(A_PDELETE, (u32)i);
		um.peer_id = __cpu_to_le16((u16)(i + 1));
		afw_htt(HTT_TLV_T2H_MSG_TYPE_PEER_UNMAP, &um, sizeof(um));
		break;
	}
	case WMI_TLV_PEER_ASSOC_CMDID: {
		const struct wmi_tlv_peer_assoc_cmd *pa = (const void *)c;
		u32 pv;
		int i;

		if (cl < sizeof(*pa))
			break;
		pv = __le32_to_cpu(pa->vdev_id);
		i = afw_peer(pv, pa->mac_addr.addr);
		if (i < 0)
			afw_err("association of unknown peer %pM", pa->mac_addr.addr);
		if (!__le32_to_cpu(pa->assoc_id))
			afw_err("peer %pM associated with AID 0", pa->mac_addr.addr);
		if (!__le32_to_cpu(pa->num_legacy_rates))
			afw_err("peer %pM associated without legacy rates",
				pa->mac_addr.addr);
		if (!__le32_to_cpu(pa->listen_intval))
			afw_err("peer %pM associated with listen interval 0",
				pa->mac_addr.addr);
		if (i >= 0)
			g_afw.peer[i].assoc = true;
		afw_log(A_PASSOC, __le32_to_cpu(pa->assoc_id));
		break;
	}
	case WMI_TLV_VDEV_INSTALL_KEY_CMDID: {
		const struct wmi_vdev_install_key_cmd *k = (const void *)c;
		struct htt_security_indication si = {};
		int i;

		if (cl < offsetof(struct wmi_vdev_install_key_cmd, key_len) + 4)
			break;
		i = afw_peer(vdev, k->peer_macaddr.addr);
		if (__le32_to_cpu(k->key_len) && i < 0)
			afw_err("key %u for unknown peer %pM",
				__le32_to_cpu(k->key_idx), k->peer_macaddr.addr);
		if (__le32_to_cpu(k->key_len) && !g_afw.vdev[vdev].up)
			afw_err("key %u on vdev %u not up",
				__le32_to_cpu(k->key_idx), vdev);
		afw_log(A_KEY, __le32_to_cpu(k->key_len));
		si.peer_id = __cpu_to_le16((u16)(i < 0 ? 0 : i + 1));
		afw_htt(HTT_TLV_T2H_MSG_TYPE_SEC_IND, &si, sizeof(si));
		break;
	}
	default:
		break;
	}
}

static int afw_errors(void *ctx)
{
	(void)ctx;
	return g_afw.errors;
}

static void afw_pump(void *ctx)
{
	(void)ctx;
	fw_flush();
}

static void afw_scan_done(void *ctx)
{
	(void)ctx;
	fw_scan_event(WMI_SCAN_EVENT_COMPLETED, WMI_SCAN_REASON_COMPLETED, 0);
}

static void afw_expect(int from, const u8 *k, int n, const char *what)
{
	int i = from;

	for (int s = 0; s < n; s++) {
		bool found = false;

		for (; i < g_afw.n; i++)
			if (g_afw.log[i].kind == k[s]) {
				found = true;
				i++;
				break;
			}
		if (!found) {
			kprintf("  %s: missing step %d (%s):\n", what, s,
				afw_name(k[s]));
			afw_dump(from);
			T_ASSERT(found);
		}
	}
}

void ath10kt_connect(void)
{
	static struct cs_dev d;
	/* the commands the original stack makes the driver send: the vdev
	 * started at the channel assignment, the beacon interval, the AP's
	 * peer, at the association its WMM parameters, the peer associated,
	 * the vdev up, the keys; at the disconnection the peer deleted, the
	 * vdev down and stopped */
	static const u8 conn[] = { A_VSTART, A_BI, A_PCREATE, A_WMM, A_PASSOC,
				   A_VUP, A_KEY, A_KEY };
	static const u8 disc[] = { A_PDELETE, A_VDOWN, A_VSTOP };
	struct cs_ap *aps[4] = { &cs_ap24, &cs_ap5, &cs_ap24, &cs_ap5 };

	need_dev();
	if (!netif_running(g_nd))
		ath10kt_glue();
	memset(&g_afw, 0, sizeof(g_afw));
	g_afw.on = true;
	g_wmi_hook = afw_wmi;
	memset(&d, 0, sizeof(d));
	d.name = "ath10k";
	d.hw = g_ar->hw;
	d.ndev = g_nd;
	d.pump = afw_pump;
	d.scan_done = afw_scan_done;
	d.fw_errors = afw_errors;
	d.netif_count = atht_netif_count;
	/* the down/up of cs_attach re-creates the vdevs: the model sees
	 * them from here on */
	cs_attach(&d);
	T_ASSERT(cs_can_sae());
	for (int a = 0; a < 4; a++) {
		int from = g_afw.n, mid = from;

		/* WPA3-Personal last: SAE, MFP (BIP in software) */
		if (a == 3)
			cs_connection_sae(aps[a]);
		else
			cs_connection(aps[a]);
		kprintf("  ath10k: firmware commands:\n");
		afw_dump(from);
		afw_expect(from, conn, ARRAY_SIZE(conn), "connection");
		for (int i = g_afw.n - 1; i >= from; i--)
			if (g_afw.log[i].kind == A_KEY) {
				mid = i;
				break;
			}
		afw_expect(mid, disc, ARRAY_SIZE(disc), "disconnection");
		T_EQ(g_afw.errors, 0);
	}
	cs_detach();
	g_wmi_hook = NULL;
	g_afw.on = false;
	fw_flush();
}

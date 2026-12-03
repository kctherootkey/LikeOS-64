/* Host test of ath11k (host/test-wifi.sh ath1x): every QMI message of
 * the driver through the QMI encoder/decoder (round trips + hostile
 * messages).  ath11k/qmi.c is part of this unit for its static message
 * descriptors.  The boot group is here too: ath11k's QMI conversation
 * with a fake firmware service over the router (a1x_t_bus.c's remote
 * node), from the server's arrival to the firmware start request.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath11k/qmi.c"
#include "ath1x_test.h"
#include "a1x_bus.h"
#include <wl/qrtr.h>

#define A1XT_MSG(ei, size) { #ei, ei, size }

static const struct a1xt_qmi_msg a11_msgs[] = {
	A1XT_MSG(qmi_wlanfw_host_cap_req_msg_v01_ei, sizeof(struct qmi_wlanfw_host_cap_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_host_cap_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_host_cap_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_ind_register_req_msg_v01_ei, sizeof(struct qmi_wlanfw_ind_register_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_ind_register_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_ind_register_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_request_mem_ind_msg_v01_ei, sizeof(struct qmi_wlanfw_request_mem_ind_msg_v01)),
	A1XT_MSG(qmi_wlanfw_respond_mem_req_msg_v01_ei, sizeof(struct qmi_wlanfw_respond_mem_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_respond_mem_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_respond_mem_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_cap_req_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_device_info_req_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlfw_device_info_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_device_info_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_cap_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_cap_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_bdf_download_req_msg_v01_ei, sizeof(struct qmi_wlanfw_bdf_download_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_bdf_download_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_bdf_download_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_m3_info_req_msg_v01_ei, sizeof(struct qmi_wlanfw_m3_info_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_m3_info_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_m3_info_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_mode_req_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_mode_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_mode_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_mode_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_cfg_req_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_cfg_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_cfg_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_cfg_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_mem_ready_ind_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_fw_ready_ind_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_cold_boot_cal_done_ind_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_wlan_ini_req_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_ini_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_ini_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_ini_resp_msg_v01)),
	A1XT_MSG(qmi_wlfw_fw_init_done_ind_msg_v01_ei, 8),
};

void a11t_qmi(void)
{
	int n = a1xt_qmi_messages(a11_msgs, (int)ARRAY_SIZE(a11_msgs),
				  atht_iters(200000));

	kprintf("ath11k: %d QMI messages, %d round trips, %d hostile "
	       "messages decoded\n", (int)ARRAY_SIZE(a11_msgs), n,
	       atht_iters(200000));
}

/* ===========================================================================
 * boot: ath11k (WCN6855 hw2.0) against a fake WLAN firmware service
 * ======================================================================== */

#define FW_NODE 9
#define FW_PORT 0x3
#define FW_CHIP_FAMILY 0x4007

struct fwsim {
	u32 client_port;
	u32 chip_id, board_id;
	int ind_reg, host_cap, mem_resp, cap, m3, cfg, mode, other;
	u32 bdf_bytes[8];	/* by bdf_type (ATH11K_QMI_BDF_TYPE_*) */
	int bdf_end[8];
	u32 m3_size;
	u64 m3_addr;
	u32 cfg_ce;
	bool done;
};

static void fw_send(struct fwsim *s, int type, u16 msg_id, u16 txn,
		    const struct qmi_elem_info *ei, const void *c)
{
	size_t len = 8192;
	void *m = qmi_encode_message(type, msg_id, &len, txn, ei, c);

	T_ASSERT(!IS_ERR(m));
	T_EQ(a1xt_rt_post(QRTR_TYPE_DATA, FW_PORT, 1, s->client_port, m,
			  (u32)len, false), 0);
	kfree(m);
}

/* the response message of every request this firmware does not model:
 * the common result TLV only */
struct fw_plain_resp {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info fw_plain_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1,
	  .elem_size = sizeof(struct qmi_response_type_v01),
	  .array_type = NO_ARRAY, .tlv_type = 0x02,
	  .offset = offsetof(struct fw_plain_resp, resp),
	  .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE },
};

static void fw_ok(struct fwsim *s, u16 msg_id, u16 txn, int result)
{
	struct fw_plain_resp r = {};

	r.resp.result = result;
	r.resp.error = result == QMI_RESULT_SUCCESS_V01 ? 0 : 1;
	fw_send(s, QMI_RESPONSE, msg_id, txn, fw_plain_resp_ei, &r);
}

static void fw_request(struct fwsim *s, const struct a1xt_pkt *p)
{
	const struct qmi_header *h = (const void *)p->data;
	u16 txn = le16_to_cpu(h->txn_id), id = le16_to_cpu(h->msg_id);
	const void *msg = p->data;
	size_t len = p->len;

	T_ASSERT(len >= sizeof(*h));
	T_EQ(h->type, QMI_REQUEST);
	switch (id) {
	case QMI_WLANFW_IND_REGISTER_REQ_V01: {
		struct qmi_wlanfw_ind_register_req_msg_v01 req = {};
		struct qmi_wlanfw_ind_register_resp_msg_v01 r = {};

		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_ind_register_req_msg_v01_ei,
					    &req) >= 0);
		T_ASSERT(req.fw_ready_enable_valid && req.fw_ready_enable);
		T_ASSERT(req.request_mem_enable_valid && req.request_mem_enable);
		s->ind_reg++;
		r.resp.result = QMI_RESULT_SUCCESS_V01;
		r.fw_status_valid = 1;
		fw_send(s, QMI_RESPONSE, id, txn,
			qmi_wlanfw_ind_register_resp_msg_v01_ei, &r);
		break;
	}
	case QMI_WLANFW_HOST_CAP_REQ_V01: {
		struct qmi_wlanfw_host_cap_req_msg_v01 req = {};
		struct qmi_wlanfw_request_mem_ind_msg_v01 ind = {};

		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_host_cap_req_msg_v01_ei,
					    &req) >= 0);
		T_ASSERT(req.num_clients_valid && req.bdf_support_valid &&
			 req.bdf_support);
		s->host_cap++;
		fw_ok(s, id, txn, QMI_RESULT_SUCCESS_V01);
		/* the firmware asks for host memory */
		ind.mem_seg_len = 3;
		ind.mem_seg[0].size = 128 * 1024;
		ind.mem_seg[0].type = QMI_WLANFW_MEM_TYPE_DDR_V01;
		ind.mem_seg[1].size = 64 * 1024;
		ind.mem_seg[1].type = QMI_WLANFW_MEM_BDF_V01;
		ind.mem_seg[2].size = 32 * 1024;
		ind.mem_seg[2].type = QMI_WLANFW_MEM_TYPE_DDR_V01;
		fw_send(s, QMI_INDICATION, QMI_WLFW_REQUEST_MEM_IND_V01, 0,
			qmi_wlanfw_request_mem_ind_msg_v01_ei, &ind);
		break;
	}
	case QMI_WLANFW_RESPOND_MEM_REQ_V01: {
		struct qmi_wlanfw_respond_mem_req_msg_v01 req = {};

		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_respond_mem_req_msg_v01_ei,
					    &req) >= 0);
		s->mem_resp++;
		T_EQ(req.mem_seg_len, 3);
		for (u32 i = 0; i < req.mem_seg_len; i++)
			T_ASSERT(req.mem_seg[i].addr && req.mem_seg[i].size);
		fw_ok(s, id, txn, QMI_RESULT_SUCCESS_V01);
		fw_send(s, QMI_INDICATION, QMI_WLFW_FW_MEM_READY_IND_V01, 0,
			qmi_wlanfw_mem_ready_ind_msg_v01_ei, &(char){ 0 });
		break;
	}
	case QMI_WLANFW_CAP_REQ_V01: {
		struct qmi_wlanfw_cap_resp_msg_v01 r = {};

		s->cap++;
		r.resp.result = QMI_RESULT_SUCCESS_V01;
		r.chip_info_valid = 1;
		r.chip_info.chip_id = s->chip_id;
		r.chip_info.chip_family = FW_CHIP_FAMILY;
		r.board_info_valid = 1;
		r.board_info.board_id = s->board_id;
		r.soc_info_valid = 1;
		r.soc_info.soc_id = 0x400c0210;
		r.fw_version_info_valid = 1;
		r.fw_version_info.fw_version = 0x110c0071;
		strscpy(r.fw_version_info.fw_build_timestamp, "2026-11-24 10:00",
			sizeof(r.fw_version_info.fw_build_timestamp));
		r.fw_build_id_valid = 1;
		strscpy(r.fw_build_id, "WLAN.HSP.1.1-HOSTTEST",
			sizeof(r.fw_build_id));
		r.num_macs_valid = 1;
		r.num_macs = 1;
		fw_send(s, QMI_RESPONSE, id, txn, qmi_wlanfw_cap_resp_msg_v01_ei,
			&r);
		break;
	}
	case QMI_WLANFW_BDF_DOWNLOAD_REQ_V01: {
		struct qmi_wlanfw_bdf_download_req_msg_v01 *req =
			kzalloc(sizeof(*req), GFP_KERNEL);
		u32 t;

		T_ASSERT(req);
		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_bdf_download_req_msg_v01_ei,
					    req) >= 0);
		T_ASSERT(req->data_valid && req->bdf_type_valid);
		t = req->bdf_type < 8 ? req->bdf_type : 0;
		s->bdf_bytes[t] += req->data_len;
		if (req->end_valid && req->end)
			s->bdf_end[t]++;
		kfree(req);
		fw_ok(s, id, txn, QMI_RESULT_SUCCESS_V01);
		break;
	}
	case QMI_WLANFW_M3_INFO_REQ_V01: {
		struct qmi_wlanfw_m3_info_req_msg_v01 req = {};

		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_m3_info_req_msg_v01_ei,
					    &req) >= 0);
		s->m3++;
		s->m3_addr = req.addr;
		s->m3_size = req.size;
		fw_ok(s, id, txn, QMI_RESULT_SUCCESS_V01);
		/* the firmware is up */
		fw_send(s, QMI_INDICATION, QMI_WLFW_FW_READY_IND_V01, 0,
			qmi_wlanfw_fw_ready_ind_msg_v01_ei, &(char){ 0 });
		break;
	}
	case QMI_WLANFW_WLAN_CFG_REQ_V01: {
		struct qmi_wlanfw_wlan_cfg_req_msg_v01 *req =
			kzalloc(sizeof(*req), GFP_KERNEL);

		T_ASSERT(req);
		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_wlan_cfg_req_msg_v01_ei,
					    req) >= 0);
		s->cfg++;
		s->cfg_ce = req->tgt_cfg_valid ? req->tgt_cfg_len : 0;
		kfree(req);
		fw_ok(s, id, txn, QMI_RESULT_SUCCESS_V01);
		break;
	}
	case QMI_WLANFW_WLAN_MODE_REQ_V01: {
		struct qmi_wlanfw_wlan_mode_req_msg_v01 req = {};

		T_ASSERT(qmi_decode_message(msg, len,
					    qmi_wlanfw_wlan_mode_req_msg_v01_ei,
					    &req) >= 0);
		s->mode++;
		/* the simulation ends here: the firmware refuses to start
		 * (the copy engines and rings behind would need the PCIe
		 * device), the driver must give up cleanly */
		fw_ok(s, id, txn, QMI_RESULT_FAILURE_V01);
		s->done = true;
		break;
	}
	default:
		s->other++;
		fw_ok(s, id, txn, QMI_RESULT_SUCCESS_V01);
		break;
	}
}

void a11t_boot(void)
{
	struct device *dev = a1xt_device("0000:05:00.0");
	const struct ath11k_hw_params *hw =
		a11t_hw_params(ATH11K_HW_WCN6855_HW20);
	struct ath11k_base *ab;
	struct fwsim s = {};
	struct a1xt_pkt *p = kzalloc(sizeof(*p), GFP_KERNEL);
	unsigned long bd_len = 0, m3_len = 0;
	unsigned char *bd;
	char dir[64], f[128];
	int t;

	T_ASSERT(p && hw);
	ab = ath11k_core_alloc(dev, 0, ATH11K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_params = *hw;
	ab->hw_rev = hw->hw_rev;
	ab->fw_mode = ATH11K_FIRMWARE_MODE_NORMAL;
	ab->qmi.service_ins_id = hw->qmi_service_ins_id;
	/* what the PCI probe sets up for QMI (pci.c) */
	ab->qmi.ce_cfg.tgt_ce = hw->target_ce_config;
	ab->qmi.ce_cfg.tgt_ce_len = hw->target_ce_count;
	ab->qmi.ce_cfg.svc_to_ce_map = hw->svc_to_ce_map;
	ab->qmi.ce_cfg.svc_to_ce_map_len = hw->svc_to_ce_map_len;
	/* a board of the WCN6855 board-2.bin: PCI ids + the chip/board id
	 * the fake firmware reports */
	ab->id.bdf_search = ATH11K_BDF_SEARCH_BUS_AND_BOARD;
	ab->id.vendor = 0x17cb;
	ab->id.device = 0x1103;
	ab->id.subsystem_vendor = 0x17cb;
	ab->id.subsystem_device = 0x3374;

	/* the firmware files the driver reads */
	snprintf(dir, sizeof(dir), "ath11k/%s", hw->fw.dir);
	snprintf(f, sizeof(f), "%s/board-2.bin", dir);
	T_EQ(atht_fw_set_file(f), 0);
	bd = atht_fw_read(f, &bd_len);
	snprintf(f, sizeof(f), "%s/regdb.bin", dir);
	T_EQ(atht_fw_set_file(f), 0);
	snprintf(f, sizeof(f), "%s/m3.bin", dir);
	T_EQ(atht_fw_set_file(f), 0);
	atht_fw_free(atht_fw_read(f, &m3_len));
	/* "bus=pci,vendor=17cb,device=1103,subsystem-vendor=17cb,
	 * subsystem-device=3374,qmi-chip-id=2,qmi-board-id=262" is there */
	s.chip_id = 2;
	s.board_id = 262;
	atht_fw_free(bd);

	/* the rings the copy engines' shadow configuration names */
	T_EQ(ath11k_hal_srng_init(ab), 0);
	/* the firmware's router node comes up and says hello */
	a1xt_rt_open(FW_NODE);
	a1xt_rt_auto_resume(true);
	T_EQ(a1xt_rt_expect(p, QRTR_TYPE_HELLO, 2000), 0);
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_HELLO, 0, 0, 0, 0), 0);
	T_EQ(ath11k_qmi_init_service(ab), 0);
	/* the WLAN firmware service appears */
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_NEW_SERVER, QMI_SERVICE_ID_WLFW,
			  ATH11K_QMI_WLFW_SERVICE_VERS_V01 |
			  ab->qmi.service_ins_id << 8, FW_NODE, FW_PORT), 0);

	for (t = 0; t < 30000 && !s.done;) {
		if (a1xt_rt_next(p, 100)) {
			t += 100;
			continue;
		}
		if (p->type != QRTR_TYPE_DATA || p->dst_port != FW_PORT)
			continue;
		s.client_port = p->src_port;
		fw_request(&s, p);
	}
	T_ASSERT(s.done);
	/* the driver gives up after the refused start, cleanly */
	for (t = 0; t < 5000 &&
	     !test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags); t += 10)
		msleep(10);
	T_ASSERT(test_bit(ATH11K_FLAG_QMI_FAIL, &ab->dev_flags));
	T_EQ(s.ind_reg, 1);
	T_EQ(s.host_cap, 1);
	T_EQ(s.mem_resp, 1);
	T_EQ(s.cap, 1);
	T_EQ(s.m3, 1);
	T_EQ(s.cfg, 1);
	T_EQ(s.mode, 1);
	/* what the driver learned and sent */
	T_EQ(ab->qmi.target.chip_id, s.chip_id);
	T_EQ(ab->qmi.target.board_id, s.board_id);
	T_EQ(ab->qmi.target.chip_family, FW_CHIP_FAMILY);
	T_EQ(ab->qmi.mem_seg_count, 3);
	T_ASSERT(s.bdf_end[ATH11K_QMI_BDF_TYPE_ELF] == 1 ||
		 s.bdf_end[ATH11K_QMI_BDF_TYPE_BIN] == 1);
	T_EQ(s.bdf_end[ATH11K_QMI_BDF_TYPE_REGDB], 1);
	T_ASSERT(s.bdf_bytes[ATH11K_QMI_BDF_TYPE_REGDB] > 0);
	T_ASSERT(s.m3_addr && s.m3_size == m3_len);
	T_EQ(s.cfg_ce, hw->target_ce_count);
	kprintf("ath11k boot: QMI server arrival -> indication register, host "
		"capabilities, memory request (3 segments) and response, "
		"target capabilities (chip %u board %u), board data %u bytes "
		"(%s) + regdb %u bytes, M3 at a DMA address (%u bytes), "
		"firmware ready -> WLAN config (%u CE pipes) + mode; refused "
		"start handled\n", s.chip_id, s.board_id,
		s.bdf_bytes[ATH11K_QMI_BDF_TYPE_ELF] +
		s.bdf_bytes[ATH11K_QMI_BDF_TYPE_BIN],
		s.bdf_end[ATH11K_QMI_BDF_TYPE_ELF] ? "ELF" : "bin",
		s.bdf_bytes[ATH11K_QMI_BDF_TYPE_REGDB], s.m3_size, s.cfg_ce);

	ath11k_qmi_deinit_service(ab);
	a1xt_rt_auto_resume(false);
	a1xt_rt_close();
	ath11k_hal_srng_deinit(ab);
	for (const char *n = "board-2.bin\0regdb.bin\0m3.bin\0"; *n;
	     n += strlen(n) + 1) {
		snprintf(f, sizeof(f), "%s/%s", dir, n);
		atht_fw_set(f, NULL, 0);
	}
	ath11k_core_free(ab);
	kfree(p);
}

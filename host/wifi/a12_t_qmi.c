/* Host test of ath12k (host/test-wifi.sh ath1x): every QMI message of
 * the driver through the QMI encoder/decoder (round trips + hostile
 * messages).  ath12k/qmi.c is part of this unit for its static message
 * descriptors.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath12k/qmi.c"
#include "ath1x_test.h"

#define A1XT_MSG(ei, size) { #ei, ei, size }

static const struct a1xt_qmi_msg a12_msgs[] = {
	A1XT_MSG(qmi_wlanfw_host_cap_req_msg_v01_ei, sizeof(struct qmi_wlanfw_host_cap_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_host_cap_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_host_cap_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_phy_cap_req_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_phy_cap_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_phy_cap_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_ind_register_req_msg_v01_ei, sizeof(struct qmi_wlanfw_ind_register_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_ind_register_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_ind_register_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_request_mem_ind_msg_v01_ei, sizeof(struct qmi_wlanfw_request_mem_ind_msg_v01)),
	A1XT_MSG(qmi_wlanfw_respond_mem_req_msg_v01_ei, sizeof(struct qmi_wlanfw_respond_mem_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_respond_mem_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_respond_mem_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_cap_req_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_cap_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_cap_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_bdf_download_req_msg_v01_ei, sizeof(struct qmi_wlanfw_bdf_download_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_bdf_download_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_bdf_download_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_m3_info_req_msg_v01_ei, sizeof(struct qmi_wlanfw_m3_info_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_m3_info_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_m3_info_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_aux_uc_info_req_msg_v01_ei, sizeof(struct qmi_wlanfw_aux_uc_info_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_aux_uc_info_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_aux_uc_info_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_mode_req_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_mode_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_mode_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_mode_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_cfg_req_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_cfg_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_cfg_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_cfg_resp_msg_v01)),
	A1XT_MSG(qmi_wlanfw_mem_ready_ind_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_fw_ready_ind_msg_v01_ei, 8),
	A1XT_MSG(qmi_wlanfw_wlan_ini_req_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_ini_req_msg_v01)),
	A1XT_MSG(qmi_wlanfw_wlan_ini_resp_msg_v01_ei, sizeof(struct qmi_wlanfw_wlan_ini_resp_msg_v01)),
};

void a12t_qmi(void)
{
	int n = a1xt_qmi_messages(a12_msgs, (int)ARRAY_SIZE(a12_msgs),
				  atht_iters(200000));

	kprintf("ath12k: %d QMI messages, %d round trips, %d hostile "
	       "messages decoded\n", (int)ARRAY_SIZE(a12_msgs), n,
	       atht_iters(200000));
}

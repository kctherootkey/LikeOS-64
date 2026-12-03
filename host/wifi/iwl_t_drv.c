/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): the
 * firmware loader of kernel/dev/nic/wireless/iwlwifi/iwl-drv.c, compiled in
 * this unit so the test reaches its file-local functions (the TLV parser,
 * the firmware callback, the name and API range rules).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/iwlwifi/iwl-drv.c"
#include "iwl_test.h"

void iwlt_fwname(struct iwl_trans *trans, char *out, size_t n,
		 unsigned int *api_min, unsigned int *api_max)
{
	char buf[FW_NAME_PRE_BUFSIZE];
	const char *pre = iwl_drv_get_fwname_pre(trans, buf);

	scnprintf(out, n, "%s", pre);
	iwl_get_ucode_api_versions(trans, api_min, api_max);
}

/* Stand-ins for the op modes (registered by the op-mode test only): each
 * records that the firmware callback chose it and fails to start, so the
 * device is handed back as after a real start failure. */
static const char *iwlt_started;

static struct iwl_op_mode *iwlt_start_dvm(struct iwl_trans *trans,
					  const struct iwl_rf_cfg *cfg,
					  const struct iwl_fw *fw,
					  struct dentry *dbgfs_dir)
{
	iwlt_started = "iwldvm";
	return ERR_PTR(-EIO);
}

static struct iwl_op_mode *iwlt_start_mvm(struct iwl_trans *trans,
					  const struct iwl_rf_cfg *cfg,
					  const struct iwl_fw *fw,
					  struct dentry *dbgfs_dir)
{
	iwlt_started = "iwlmvm";
	return ERR_PTR(-EIO);
}

static struct iwl_op_mode *iwlt_start_mld(struct iwl_trans *trans,
					  const struct iwl_rf_cfg *cfg,
					  const struct iwl_fw *fw,
					  struct dentry *dbgfs_dir)
{
	iwlt_started = "iwlmld";
	return ERR_PTR(-EIO);
}

static const struct iwl_op_mode_ops iwlt_dvm_ops = { .start = iwlt_start_dvm };
static const struct iwl_op_mode_ops iwlt_mvm_ops = { .start = iwlt_start_mvm };
static const struct iwl_op_mode_ops iwlt_mld_ops = { .start = iwlt_start_mld };

void iwlt_fake_opmodes(bool on)
{
	if (on) {
		iwl_opmode_register("iwldvm", &iwlt_dvm_ops);
		iwl_opmode_register("iwlmvm", &iwlt_mvm_ops);
		iwl_opmode_register("iwlmld", &iwlt_mld_ops);
	} else {
		iwl_opmode_deregister("iwldvm");
		iwl_opmode_deregister("iwlmvm");
		iwl_opmode_deregister("iwlmld");
	}
}

/* The driver state the firmware callback leaves behind, read when it hands
 * the device back (device_release_driver(), the test's own). */
struct iwlt_load *iwlt_cur;
static struct iwl_drv *iwlt_cur_drv;

void iwlt_release_snapshot(void)
{
	struct iwl_drv *drv = iwlt_cur_drv;
	struct iwlt_load *r = iwlt_cur;

	if (!drv || !r)
		return;
	r->released++;
	r->parsed = drv->fw.img[IWL_UCODE_REGULAR].num_sec > 0;
	r->fw_type = drv->fw.type;
	r->ucode_ver = drv->fw.ucode_ver;
	r->n_secs = drv->fw.img[IWL_UCODE_REGULAR].num_sec;
	r->n_init_secs = drv->fw.img[IWL_UCODE_INIT].num_sec;
	scnprintf(r->fw_version, sizeof(r->fw_version), "%s",
		  drv->fw.fw_version);
	scnprintf(r->last_name, sizeof(r->last_name), "%s",
		  drv->firmware_name);
	r->n_cmd_versions = drv->fw.ucode_capa.n_cmd_versions;
	r->opmode = iwlt_started;
	r->tlc_offload = fw_has_capa(&drv->fw.ucode_capa,
				     IWL_UCODE_TLV_CAPA_TLC_OFFLOAD);
	r->gen2 = drv->trans->mac_cfg->gen2;
	iwlt_started = NULL;
	/* the remove path frees the driver state */
	iwl_drv_stop(drv);
	iwlt_cur_drv = NULL;
}

/* The firmware callback with `fw' as the loaded file, the driver set up as
 * iwl_drv_start() does, `fw_index' the API number of the file (core numbers
 * encoded).  Returns when the device was handed back (success: no op mode
 * here; failure: after the lower versions were tried). */
int iwlt_load_file(struct iwl_trans *trans, const struct firmware *fw,
		   int fw_index, const char *name, struct iwlt_load *r)
{
	struct iwl_drv *drv = kzalloc(sizeof(*drv), GFP_KERNEL);
	int spins = 0;

	if (!drv)
		return -ENOMEM;
	drv->trans = trans;
	drv->dev = trans->dev;
	init_completion(&drv->request_firmware_complete);
	INIT_LIST_HEAD(&drv->list);
	drv->trans->dbg.domains_bitmap = IWL_TRANS_FW_DBG_DOMAIN(drv->trans);
	drv->fw_index = fw_index;
	scnprintf(drv->firmware_name, sizeof(drv->firmware_name), "%s", name);
	iwlt_cur = r;
	iwlt_cur_drv = drv;
	iwl_req_fw_callback(fw, drv);
	while (!r->released && spins++ < 100000) {
		firmware_flush_async();
		h_usleep(100);
	}
	iwlt_cur = NULL;
	return r->released ? 0 : -ETIMEDOUT;
}

/* The parser alone (as the callback runs it, without the op mode and the
 * retry): 0 when the image parsed and its sections were copied. */
int iwlt_parse_only(struct iwl_trans *trans, const u8 *data, size_t len)
{
	struct iwl_drv *drv;
	struct iwl_firmware_pieces *pieces;
	struct firmware fw = { .size = len, .data = data };
	const struct iwl_ucode_header *ucode;
	bool usniffer_images = false;
	int err, i;

	if (len < 4)
		return -EINVAL;
	drv = kzalloc(sizeof(*drv), GFP_KERNEL);
	pieces = kzalloc(sizeof(*pieces), GFP_KERNEL);
	if (!drv || !pieces) {
		kfree(drv);
		kfree(pieces);
		return -ENOMEM;
	}
	drv->trans = trans;
	drv->dev = trans->dev;
	INIT_LIST_HEAD(&drv->list);
	drv->fw.ucode_capa.max_probe_length = IWL_DEFAULT_MAX_PROBE_LENGTH;
	drv->fw.ucode_capa.standard_phy_calibration_size =
		IWL_DEFAULT_STANDARD_PHY_CALIBRATE_TBL_SIZE;
	drv->fw.ucode_capa.n_scan_channels = IWL_DEFAULT_SCAN_CHANNELS;
	ucode = (const struct iwl_ucode_header *)data;
	if (ucode->ver)
		err = iwl_parse_v1_v2_firmware(drv, &fw, pieces);
	else
		err = iwl_parse_tlv_firmware(drv, &fw, pieces,
					     &drv->fw.ucode_capa,
					     &usniffer_images);
	if (!err && drv->fw.type == IWL_FW_DVM &&
	    validate_sec_sizes(drv, pieces, trans->cfg))
		err = -EINVAL;
	for (i = 0; !err && i < IWL_UCODE_TYPE_MAX; i++)
		if (iwl_alloc_ucode(drv, pieces, i))
			err = -ENOMEM;
	iwl_dealloc_ucode(drv);
	for (i = 0; i < ARRAY_SIZE(pieces->img); i++)
		kfree(pieces->img[i].sec);
	kfree(pieces->dbg_mem_tlv);
	kfree(pieces);
	iwl_dbg_tlv_free(trans);
	kfree(drv);
	return err;
}

/* The op modes the driver would pick for a parsed image. */
const char *iwlt_opmode_name(int which)
{
	return which >= 0 && which < (int)ARRAY_SIZE(iwlwifi_opmode_table) ?
		       iwlwifi_opmode_table[which].name : NULL;
}

void iwlt_drv_init_tables(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(iwlwifi_opmode_table); i++)
		INIT_LIST_HEAD(&iwlwifi_opmode_table[i].drv);
}

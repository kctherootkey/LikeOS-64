/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): what the
 * wrapper units (iwl_t_drv.c, iwl_t_pci.c, iwl_t_pnvm.c) offer the test.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_IWL_TEST_H
#define HOST_WIFI_IWL_TEST_H

struct iwl_trans;
struct iwl_mac_cfg;
struct iwl_rf_cfg;
struct iwl_dev_info;
struct firmware;

/* What the firmware callback left when it handed the device back. */
struct iwlt_load {
	int released; /* device_release_driver() calls */
	int parsed; /* runtime image sections present */
	int fw_type;
	unsigned int ucode_ver;
	int n_secs, n_init_secs;
	unsigned int n_cmd_versions;
	char fw_version[64];
	char last_name[64];
	const char *opmode; /* the op mode started (fake op modes only) */
	int tlc_offload; /* rate scaling and TX A-MPDU in the firmware */
	int gen2; /* the second-generation transport */
};

/* iwl_t_drv.c */
void iwlt_fwname(struct iwl_trans *trans, char *out, size_t n,
		 unsigned int *api_min, unsigned int *api_max);
int iwlt_load_file(struct iwl_trans *trans, const struct firmware *fw,
		   int fw_index, const char *name, struct iwlt_load *r);
int iwlt_parse_only(struct iwl_trans *trans, const unsigned char *data,
		    size_t len);
void iwlt_release_snapshot(void);
void iwlt_drv_init_tables(void);
void iwlt_fake_opmodes(_Bool on);
const char *iwlt_opmode_name(int which);

/* iwl_t_pci.c */
/* The table entry the PCI core binds for vendor 8086 (first match in
 * table order), NULL when the device is not in it. */
const struct iwl_mac_cfg *iwlt_pci_mac_cfg(unsigned short device,
					   unsigned short subdevice);
/* The device information the probe picks (as iwl_pci_gen1_2_probe()). */
const struct iwl_dev_info *iwlt_dev_info(const struct iwl_mac_cfg *mac,
					 unsigned short device,
					 unsigned short subdevice,
					 unsigned int rf_id);
/* Table walks: the number of entries; entry i (NULL past the end). */
int iwlt_pci_ids(void);
int iwlt_pci_id(int i, unsigned short *device, unsigned short *subdevice,
		const struct iwl_mac_cfg **mac);
int iwlt_dev_infos(void);
const struct iwl_dev_info *iwlt_dev_info_at(int i);

/* iwl_t_pnvm.c */
int iwlt_pnvm_parse(struct iwl_trans *trans, const unsigned char *data,
		    size_t len, int *n_chunks);

#endif /* HOST_WIFI_IWL_TEST_H */
